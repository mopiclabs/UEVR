"""Self-test of the pilot's robustness to small screen changes (no game, no runtime service):

- UI shift: a checkpoint found on a synthetic screen shifted sideways only with the wider search, at the right
  offset; a vertical shift or one past the margin still misses; with no shift the score is exactly the one of the
  matcher before the change (a copy of it below); precedence (checkpoint margin > --ui-shift > recipe > service);
  the guard read from a service environment, and another process's environment read for real.
- Look on a miss: a stubbed pilot (fake screens and keys) with look off, no answer, a wrong id, an input that is not
  allowed, and a good answer through the `look answer` CLI; `look wait` exits on a request and on a timeout.

Usage: python selftest_robust.py <work dir>"""
import json
import math
import os
import random
import subprocess
import sys
import threading
import time

TOOLS = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, TOOLS)
import gamepilot  # noqa: E402
from PIL import Image, ImageFilter  # noqa: E402

work = sys.argv[1]
os.makedirs(work, exist_ok=True)
fails = 0


def check(name, ok, detail=""):
    global fails
    print(("ok    " if ok else "FAIL  ") + name + ("" if ok else f"  {detail}"))
    fails += 0 if ok else 1


def old_match(img, ref, region, margin, ncc_only=False):
    """gamepilot._match as it was before the UI shift (6ba93284), to prove the default path unchanged."""
    import numpy as np
    from numpy.lib.stride_tricks import sliding_window_view
    x, y, w, h = region
    k = max(1.0, w / gamepilot.MATCH_WIDTH)
    rw, rh = max(4, int(round(w / k))), max(4, int(round(h / k)))
    kx, ky = w / rw, h / rh
    m = max(1, int(math.ceil(margin / k)))
    r = np.asarray(ref.convert("L").resize((rw, rh), Image.BILINEAR, box=(0, 0, w, h)), dtype=np.float64)
    rc = r - r.mean()
    rnorm = math.sqrt(float((rc * rc).sum()))
    flat = rnorm < 3.0 * math.sqrt(rw * rh)
    gray = img.convert("L")
    aw, ah = rw + 2 * m, rh + 2 * m
    mx, my = m * kx, m * ky
    best, best_mad = -math.inf, 0.0
    for px in ((0.0, 0.5) if kx > 2 else (0.0,)):
        for py in ((0.0, 0.5) if ky > 2 else (0.0,)):
            bx, by = x - mx + px * kx, y - my + py * ky
            x0, y0 = int(math.floor(bx)), int(math.floor(by))
            x1, y1 = int(math.ceil(bx + w + 2 * mx)), int(math.ceil(by + h + 2 * my))
            area = gray.crop((x0, y0, x1, y1))
            box = (bx - x0, by - y0, bx - x0 + w + 2 * mx, by - y0 + h + 2 * my)
            a = np.asarray(area.resize((aw, ah), Image.BILINEAR, box=box), dtype=np.float64)
            wins = sliding_window_view(a, (rh, rw))
            wins = wins[:wins.shape[0] - (py > 0), :wins.shape[1] - (px > 0)]
            mads = np.abs(wins - r).mean(axis=(2, 3))
            if flat:
                scores = 1.0 - mads / 64.0
            else:
                wc = wins - wins.mean(axis=(2, 3), keepdims=True)
                wn = np.sqrt((wc * wc).sum(axis=(2, 3)))
                num = (wc * rc).sum(axis=(2, 3))
                scores = np.where(wn > 0, num / np.maximum(wn * rnorm, 1e-9), 0.0)
            i = np.unravel_index(int(np.argmax(scores)), scores.shape)
            if scores[i] > best:
                best, best_mad = float(scores[i]), float(mads[i])
    if ncc_only:
        return best
    return min(best, 1.0 - max(0.0, best_mad - 20.0) / 40.0)


def texture(seed, size=(1280, 720), block=6):
    """A screen with fine UI-like detail (text strokes at the matcher's scale): random grey blocks of `block` px,
    slightly blurred. A shift of a couple of blocks decorrelates it, as it does real menu text."""
    rnd = random.Random(seed)
    small = Image.new("L", (size[0] // block + 1, size[1] // block + 1))
    small.putdata([rnd.randrange(20, 235) for _ in range(small.size[0] * small.size[1])])
    img = small.resize((small.size[0] * block, small.size[1] * block), Image.NEAREST).crop((0, 0) + size)
    return img.filter(ImageFilter.GaussianBlur(0.6)).convert("RGB")


def shifted(img, dx, dy):
    """img moved by (dx, dy), the uncovered edge black (like a UI quad drawn further left / right)."""
    out = Image.new("RGB", img.size)
    out.paste(img, (dx, dy))
    return out


# --- UI shift: synthetic screens
base = texture(1)
region = [500, 300, 200, 60]
x, y, w, h = region
ref = base.crop((x, y, x + w, y + h))
ui = (gamepilot.DEFAULT_MARGIN + gamepilot.UI_SHIFT_PX, gamepilot.DEFAULT_MARGIN)
res = {}
for dx, dy in [(0, 0), (6, 0), (12, 0), (-12, 0), (30, 0), (-40, 0), (60, 0), (0, 12), (12, 12)]:
    img = shifted(base, dx, dy)
    res[(dx, dy)] = (gamepilot.match_score(img, ref, region, 8, detail=True),
                     gamepilot.match_score(img, ref, region, ui, detail=True))
s8, s40 = res[(0, 0)]
check("no shift: found at margin 8 and with the wider search, at offset 0", s8[0] > 0.95 and s40[0] > 0.95
      and abs(s40[1]) < 2 and abs(s40[2]) < 2, res[(0, 0)])
check("6 px sideways: within the default margin", res[(6, 0)][0][0] > 0.9, res[(6, 0)])
for d in (12, -12, 30, -40):
    s8, s40 = res[(d, 0)]
    check(f"{d:+d} px sideways: missed at margin 8 ({s8[0]:.2f}), found with the UI shift ({s40[0]:.2f}) at dx {s40[1]:+.1f}",
          s8[0] < 0.8 and s40[0] > 0.9 and abs(s40[1] - d) <= 3 and abs(s40[2]) <= 2, res[(d, 0)])
check("60 px sideways (past 48): still missed", res[(60, 0)][1][0] < 0.8, res[(60, 0)])
check("12 px down: still missed (the shift is sideways only)", res[(0, 12)][1][0] < 0.8, res[(0, 12)])
check("12 px sideways and 12 down: still missed", res[(12, 12)][1][0] < 0.8, res[(12, 12)])

# a different screen does not match the wider search either
other = texture(2)
check("another screen: no match with the UI shift", gamepilot.match_score(other, ref, region, ui) < 0.5,
      gamepilot.match_score(other, ref, region, ui))

# --- no shift: exactly the matcher before the change (scalar margin, highlight too, flat references)
same = True
detail = []
rnd = random.Random(7)
for case in range(40):
    img = texture(100 + case)
    if case % 3 == 0:
        img = shifted(img, rnd.randrange(-10, 11), rnd.randrange(-10, 11))
    rx, ry = rnd.randrange(0, 1100), rnd.randrange(0, 640)
    rw_, rh_ = rnd.choice([(30, 12), (64, 20), (200, 60), (400, 40), (150, 150)])
    src = texture(200 + case) if case % 4 == 0 else img
    rf = src.crop((rx, ry, rx + rw_, ry + rh_))
    if case % 10 == 0:
        rf = Image.new("RGB", (rw_, rh_), (90, 90, 90))       # flat reference
    reg = [rx, ry, rw_, rh_]
    margin = rnd.choice([1, 4, 8, 16, 48])
    a, b = gamepilot.match_score(img, rf, reg, margin), old_match(img, rf, reg, margin)
    c = gamepilot.match_score(img, rf, reg, margin, detail=True)[0]
    hl_new = gamepilot.match_score(img, rf, reg, margin, "highlight")
    hl_ncc_old = old_match(img, rf, reg, margin, ncc_only=True)
    live, want = gamepilot.mean_color(img.crop((rx, ry, rx + rw_, ry + rh_))), gamepilot.mean_color(rf)
    color = 1.0 - max(0.0, max(abs(p - q) for p, q in zip(live, want)) - 40.0) / 40.0
    hl_old = color if hl_ncc_old >= 0.4 else 0.0
    if not (a == b == c and hl_new == hl_old):
        same = False
        detail.append((case, a, b, c, hl_new, hl_old))
check("40 random cases, no UI shift: scores identical to the matcher before the change (shape and highlight)",
      same, detail[:3])
check("checkpoint_margin: default 8 as a plain number without a shift",
      gamepilot.checkpoint_margin({}, 0) == 8 and isinstance(gamepilot.checkpoint_margin({}, 0), int))
check("checkpoint_margin: a checkpoint's own margin wins over the shift",
      gamepilot.checkpoint_margin({"margin": 48}, 40) == 48 and gamepilot.checkpoint_margin({"margin": 8}, 40) == 8)
check("checkpoint_margin: shift 40 -> 48 sideways, 8 up/down", gamepilot.checkpoint_margin({}, 40) == (48, 8))
check("checkpoint_margin: a highlight checkpoint is never widened",
      gamepilot.checkpoint_margin({"mode": "highlight"}, 40) == 8)

# --- one-colour references: the wider search finds nothing in them and slides them off the screen's edge
black_ref, black_reg = Image.new("RGB", (60, 520)), [0, 100, 60, 520]
menu = Image.new("RGB", (1280, 720), (1, 1, 1))                 # a dark menu, not the pure black of a fade
s8, s40 = (gamepilot.match_score(menu, black_ref, black_reg, m) for m in (8, ui))
check("a black reference at the screen's edge: the wider search does match a dark menu better (why it is pinned)",
      s40 > s8, (s8, s40))
widened, flat_seen = [], []
recipes_dir = os.path.join(TOOLS, "recipes")
for fn in sorted(os.listdir(recipes_dir)):
    if not fn.endswith(".json"):
        continue
    path = os.path.join(recipes_dir, fn)
    rec = gamepilot.load_recipe(path)
    for name, cp in rec["checkpoints"].items():
        image = os.path.join(gamepilot.checkpoint_dir(path, rec), cp["image"])
        if not os.path.exists(image):                           # a draft recipe's "todo" checkpoint
            continue
        with Image.open(image) as im:
            lo, hi = im.convert("L").getextrema()
        if hi - lo <= 12:
            flat_seen.append(f"{fn}:{name}")
            if gamepilot.checkpoint_margin(cp, 40) != gamepilot.checkpoint_margin(cp, 0):
                widened.append(f"{fn}:{name}")
check(f"recipes: no one-colour reference is widened by the UI shift ({len(flat_seen)} looked at)",
      not widened and "Stray-ending.json:ending_black" in flat_seen, (widened, flat_seen))
for fn, name in (("Stray-ending.json", "ending_black"), ("Expedition33.json", "load_confirm"),
                 ("Expedition33-save.json", "load_confirm"), ("Tekken8Demo-arcadequest.json", "aq_skip_confirm")):
    cp = gamepilot.load_recipe(os.path.join(recipes_dir, fn))["checkpoints"][name]
    check(f"recipes: {fn} {name} keeps today's search", gamepilot.checkpoint_margin(cp, 40) == 8, cp)

# --- where the shift comes from
on_env = {"MOPIC_AUTOCONV_GUARD": "on", "MOPIC_MODE": "sbs"}
svc_on, svc_off = [(11, "monado-service.exe", on_env)], [(12, "monado-service.exe", {"MOPIC_MODE": "sbs"})]
check("guard: unset / empty / off = no shift", all(not gamepilot.guard_state(e)[0] for e in
      ({}, {"MOPIC_AUTOCONV_GUARD": ""}, {"MOPIC_AUTOCONV_GUARD": "off"}, {"MOPIC_AUTOCONV_UI_FOLLOW": "true"})))
check("guard: on / a preset name / a guard control file = shift", all(gamepilot.guard_state(e)[0] for e in
      ({"MOPIC_AUTOCONV_GUARD": "on"}, {"MOPIC_AUTOCONV_GUARD": "V05C08D"}, {"MOPIC_AUTOCONV_GUARD_FILE": "c:\\x.txt"})))
on, desc = gamepilot.guard_state({"MOPIC_AUTOCONV_GUARD": "on", "MOPIC_AUTOCONV_UI_FOLLOW": "0"})
check("guard: the UI follow setting is reported", on and "MOPIC_AUTOCONV_UI_FOLLOW=0" in desc, desc)
check("auto: guard on -> 40 px from the service", gamepilot.ui_shift_for(None, {}, svc_on)[0] == 40
      and "pid 11" in gamepilot.ui_shift_for(None, {}, svc_on)[1])
check("auto: scaled with max_width (1920 -> 60)", gamepilot.ui_shift_for(None, {}, svc_on, 1920)[0] == 60)
check("auto: guard off / no service / unreadable env -> 0", gamepilot.ui_shift_for(None, {}, svc_off) == (0, "")
      and gamepilot.ui_shift_for(None, {}, []) == (0, "")
      and gamepilot.ui_shift_for(None, {}, [(13, "monado-service.exe", None)]) == (0, ""))
check("recipe ui_shift wins over the service", gamepilot.ui_shift_for(None, {"ui_shift": 0}, svc_on) == (0, "recipe ui_shift")
      and gamepilot.ui_shift_for(None, {"ui_shift": 20}, svc_off)[0] == 20)
check("--ui-shift wins over the recipe and the service", gamepilot.ui_shift_for(0, {"ui_shift": 20}, svc_on) == (0, "--ui-shift")
      and gamepilot.ui_shift_for(25, {}, svc_off)[0] == 25)
check("recipe_problems: ui_shift and look_inputs checked", gamepilot.recipe_problems({}) == []
      and gamepilot.recipe_problems({"ui_shift": 40, "look_inputs": ["enter"]}) == []
      and len(gamepilot.recipe_problems({"ui_shift": -1})) == 1 and len(gamepilot.recipe_problems({"ui_shift": True})) == 1
      and len(gamepilot.recipe_problems({"look_inputs": "enter"})) == 1
      and len(gamepilot.recipe_problems({"look_inputs": ["click"]})) == 1)

# another process's environment, read for real (a child python that only sleeps)
env = dict(os.environ, MOPIC_AUTOCONV_GUARD="on", MOPIC_SELFTEST_MARK="x=y z")
child = subprocess.Popen([sys.executable, "-c", "import time; time.sleep(30)"], env=env)
try:
    got = None
    for attempt in range(20):
        got = gamepilot.process_environment(child.pid)
        if got and "MOPIC_SELFTEST_MARK" in got:
            break
        time.sleep(0.1)
    check("process_environment reads another process's environment", got is not None
          and got.get("MOPIC_AUTOCONV_GUARD") == "on" and got.get("MOPIC_SELFTEST_MARK") == "x=y z",
          {k: v for k, v in (got or {}).items() if k.startswith("MOPIC")})
finally:
    child.kill()
    child.wait()
check("process_environment of a pid that is gone: None", gamepilot.process_environment(child.pid) is None)
real_read = gamepilot._process_environment


def broken(pid):
    raise OSError("layout")


gamepilot._process_environment = broken
check("process_environment fails soft: an error inside = None", gamepilot.process_environment(os.getpid()) is None)
gamepilot._process_environment = real_read

# --- stubbed pilot: fake screens and keys
gamepilot.find_window = lambda proc: 1
gamepilot.is_locked = lambda: False
gamepilot.focus = lambda hwnd: True
gamepilot.LOOK_SETTLE_S = 0.1
pressed = []
gamepilot.press = lambda name, hold_ms=80: pressed.append(name)
clicked = []

rdir = os.path.join(work, "recipe")
os.makedirs(os.path.join(rdir, "r"), exist_ok=True)
ref.save(os.path.join(rdir, "r", "a.png"))
blank = Image.new("RGB", (1280, 720), (20, 24, 30))


def write_recipe(name, extra=None, cp_extra=None, steps=None):
    recipe = {"game": "selftest", "process": "selftestgame", "source": "mopic", "max_width": 1280, "images": "r",
              "checkpoints": {"a": dict({"image": "a.png", "region": region, "threshold": 0.8}, **(cp_extra or {}))},
              "steps": steps or [{"wait_for": "a", "timeout": 0.3, "press": "enter", "every": 5}]}
    recipe.update(extra or {})
    path = os.path.join(rdir, name + ".json")
    with open(path, "w", encoding="utf-8") as f:
        json.dump(recipe, f)
    return path


class FakePilot(gamepilot.Pilot):
    """Screens from a list (the last one repeats); after an input, `after_input` (if set) is shown."""
    def __init__(self, *a, screens=None, after_input=None, **kw):
        super().__init__(*a, **kw)
        self.screens = list(screens or [blank])
        self.after_input = after_input
        self.inputs = 0

    def game_running(self):
        return True

    def grab(self):
        if self.after_input is not None and (len(pressed) or len(clicked)) > self.inputs_at_start:
            return self.after_input, {}
        return (self.screens.pop(0) if len(self.screens) > 1 else self.screens[0]), {}

    def click(self, x, y, button="left", double=False, strict=True):
        clicked.append((x, y))

    def run(self, *a, **kw):
        self.inputs_at_start = len(pressed) + len(clicked)
        return super().run(*a, **kw)


def pilot_run(name, recipe_path, **kw):
    out = os.path.join(work, name)
    status = os.path.join(out, "status.json")
    os.makedirs(out, exist_ok=True)
    screens = kw.pop("screens", None)
    after = kw.pop("after_input", None)
    p = FakePilot("selftestgame", recipe_path, out, status, kw.pop("source", None), {}, screens=screens,
                  after_input=after, **kw)
    t0 = time.time()
    ok = p.run()
    p.logf.close()
    with open(os.path.join(out, "pilot.log"), encoding="utf-8") as f:
        log = f.read()
    with open(status, encoding="utf-8") as f:
        st = json.load(f)
    return ok, st, log, out, time.time() - t0


plain = write_recipe("plain")
# the UI shift inside a run
ok, st, log, out, _ = pilot_run("shift-recipe", write_recipe("shift-recipe", {"ui_shift": 40}),
                                screens=[shifted(base, 12, 0)], ui_shift=None)
check("run: a screen 12 px sideways is reached with the recipe's ui_shift, offset in the log",
      st["state"] == "done" and "reached a (score" in log and "dx +1" in log and "margin 48x8" in log
      and st.get("ui_shift", {}).get("px") == 40, log[-600:])
ok, st, log, out, _ = pilot_run("shift-cli0", write_recipe("shift-cli0", {"ui_shift": 40}),
                                screens=[shifted(base, 12, 0)], ui_shift=0)
check("run: --ui-shift 0 wins over the recipe (missed, no ui_shift in the status)",
      st["state"] == "failed" and st["error_kind"] == "checkpoint" and "ui_shift" not in st, st.get("error"))
ok, st, log, out, _ = pilot_run("shift-own-margin", write_recipe("shift-own", {"ui_shift": 40}, {"margin": 8}),
                                screens=[shifted(base, 12, 0)], ui_shift=None)
check("run: a checkpoint's own margin wins over the recipe's ui_shift", st["state"] == "failed", st.get("error"))
ok, st, log, out, _ = pilot_run("noshift", plain, screens=[base], ui_shift=0)
check("run without a shift: the log line as before (no offset, no ui shift line)",
      st["state"] == "done" and "ui shift" not in log and "dx" not in log and "  reached a (score 1.00)\n" in log, log)

# only for screens read from the runtime's output
for what, kw in (("a \"window\" recipe", {"recipe_path": write_recipe("win", {"source": "window", "ui_shift": 40})}),
                 ("-NoInject (--source window) with --ui-shift 40", {"recipe_path": plain, "source": "window", "ui_shift": 40})):
    ok, st, log, out, _ = pilot_run("window-" + str(len(what)), screens=[shifted(base, 12, 0)], **kw)
    check(f"run: {what}: the shift is not used, said once", st["state"] == "failed" and "ui_shift" not in st
          and log.count("not used, the screens are read from the game window") == 1, log[-500:])

# the service lookup: once while its answer stands, again after a read that failed
real_processes, real_env = gamepilot.processes, gamepilot.process_environment
answers, reads = [], []


def fake_env(pid):
    reads.append(pid)
    return answers.pop(0) if len(answers) > 1 else answers[0]


gamepilot.processes = lambda: [(77, "monado-service.exe")]
gamepilot.process_environment = fake_env
three = [{"wait_for": "a", "timeout": 0.3}] * 3
try:
    answers[:] = [None, None, on_env]
    ok, st, log, out, _ = pilot_run("env-retry", write_recipe("env-retry", steps=three), screens=[base])
    check("service environment not readable at first: read again at the next steps, then the shift is on",
          len(reads) == 3 and st.get("ui_shift", {}).get("px") == 40 and log.count("could not read") == 1, (reads, log))
    reads.clear()
    answers[:] = [on_env]
    ok, st, log, out, _ = pilot_run("env-once", write_recipe("env-once", steps=three), screens=[base])
    check("service environment read: not read again while the service is the same", len(reads) == 1, reads)
    reads.clear()
    ok, st, log, out, _ = pilot_run("env-window", write_recipe("env-window", {"source": "window"}, steps=three),
                                    screens=[base])
    check("a \"window\" recipe with the guard on: the service is not looked at, no shift",
          not reads and "ui shift" not in log and st["state"] == "done", (reads, log))
finally:
    gamepilot.processes, gamepilot.process_environment = real_processes, real_env

# run-test.ps1 -LookDir: the folder as one argument, whatever it ends in
ps = r"""$ast = [System.Management.Automation.Language.Parser]::ParseFile($env:ST_RUNTEST, [ref]$null, [ref]$null)
$f = $ast.Find({ param($n) $n -is [System.Management.Automation.Language.FunctionDefinitionAst] -and $n.Name -eq "ConvertTo-QuotedArg" }, $true)
Invoke-Expression $f.Extent.Text
foreach ($d in ($env:ST_DIRS -split "\|")) {
    $a = @("-c", "`"import sys;print(ascii(sys.argv[1:]))`"", "--look-dir", (ConvertTo-QuotedArg $d), "--last", "z")
    Start-Process -FilePath $env:ST_PY -ArgumentList $a -NoNewWindow -Wait -RedirectStandardOutput $env:ST_OUT
    Get-Content -LiteralPath $env:ST_OUT
}"""
dirs = ["D:\\x y", "D:\\x y\\", "D:\\", "D:\\x\\\\"]
script = os.path.join(work, "quoted-arg.ps1")
with open(script, "w", encoding="ascii") as f:
    f.write(ps)
r = subprocess.run(["powershell", "-NoProfile", "-ExecutionPolicy", "Bypass", "-File", script], capture_output=True, text=True,
                   env=dict(os.environ, ST_RUNTEST=os.path.join(TOOLS, "run-test.ps1"), ST_DIRS="|".join(dirs),
                            ST_PY=sys.executable, ST_OUT=os.path.join(work, "quoted-arg.txt")))
check("run-test -LookDir: a folder ending in a backslash arrives whole, with the arguments after it",
      r.stdout.split("\n")[:-1] == [ascii(["--look-dir", d, "--last", "z"]) for d in dirs], r.stdout + r.stderr)
with open(os.path.join(TOOLS, "run-test.ps1"), encoding="utf-8-sig") as f:
    check("run-test -LookDir goes through ConvertTo-QuotedArg", '"--look-dir", (ConvertTo-QuotedArg $LookDir)' in f.read())

# --- look on a miss
pressed.clear()
ok, st, log, out, took = pilot_run("look-off", plain, screens=[blank], ui_shift=0)
check("look off: fails as before, no request written, no look in the status",
      st["state"] == "failed" and st["error_kind"] == "checkpoint" and "looks" not in st and "look" not in st
      and not os.path.exists(os.path.join(out, gamepilot.LOOK_REQUEST)) and took < 3, (st.get("error"), took))
ok, st, log, out, took = pilot_run("look-noanswer", plain, screens=[blank], ui_shift=0, look_s=1.0)
req = gamepilot.read_json_quiet(os.path.join(out, gamepilot.LOOK_REQUEST))
check("look, no answer: fails after the wait, request closed, screenshot named",
      st["state"] == "failed" and st["looks"][0]["outcome"] == "no_answer" and req["state"] == "closed"
      and req["shot"] and os.path.exists(req["shot"]) and "FAILED-a" in req["shot"] and 1.0 <= took < 4
      and req["allowed"] == ["none", "esc", "up", "down", "left", "right", "enter"], (st.get("looks"), req, took))
ok, st, log, out, took = pilot_run("look-ok-nomiss", plain, screens=[base], ui_shift=0, look_s=30.0)
check("look on, no miss: nothing written, no wait", st["state"] == "done" and "looks" not in st
      and not os.path.exists(os.path.join(out, gamepilot.LOOK_REQUEST)) and took < 3, took)


def answer_later(out, payload_fn, delay=0.3):
    """Wait for the request, then write an answer made from it (in a thread, like the driving session)."""
    def go():
        path = os.path.join(out, gamepilot.LOOK_REQUEST)
        for attempt in range(100):
            req = gamepilot.read_json_quiet(path)
            if req and req.get("state") == "open":
                time.sleep(delay)
                payload_fn(req)
                return
            time.sleep(0.05)
    t = threading.Thread(target=go, daemon=True)
    t.start()
    return t


def write_answer(out, data):
    gamepilot.write_json_atomic(os.path.join(out, gamepilot.LOOK_ANSWER), data)


out = os.path.join(work, "look-wrongid")
answer_later(out, lambda req: write_answer(out, {"id": "old", "input": "esc"}))
ok, st, log, out, took = pilot_run("look-wrongid", plain, screens=[blank], after_input=base, ui_shift=0, look_s=1.5)
check("look, answer with another id: ignored, fails as before", st["state"] == "failed"
      and st["looks"][0]["outcome"] == "no_answer" and "ignoring" in log and not pressed, (st.get("looks"), pressed))
out = os.path.join(work, "look-refused")
answer_later(out, lambda req: write_answer(out, {"id": req["id"], "input": "space"}))
ok, st, log, out, took = pilot_run("look-refused", plain, screens=[blank], after_input=base, ui_shift=0, look_s=5)
check("look, an input that is not allowed (space): refused, nothing pressed, fails", st["state"] == "failed"
      and st["looks"][0]["outcome"] == "refused" and not pressed and took < 4, (st.get("looks"), pressed, took))
out = os.path.join(work, "look-esc")
gp = os.path.join(TOOLS, "gamepilot.py")
cli = {}


def via_cli(req):
    r = subprocess.run([sys.executable, gp, "-", "look", "answer", out, "enter"], capture_output=True, text=True)
    cli["enter"] = r.returncode
    r = subprocess.run([sys.executable, gp, "-", "look", "answer", out, "click"], capture_output=True, text=True)
    cli["click"] = (r.returncode, r.stdout)
    r = subprocess.run([sys.executable, gp, "-", "look", "answer", out, "esc", "--why", "store promo"],
                       capture_output=True, text=True)
    cli["esc"] = r.returncode


steps = [{"wait_for": "a", "timeout": 0.3}]
answer_later(out, via_cli, delay=0)
ok, st, log, out, took = pilot_run("look-esc", write_recipe("noenter", steps=steps), screens=[blank], after_input=base,
                                   ui_shift=0, look_s=20)
check("look answer CLI: a click the step doesn't have is refused (exit 1)", cli.get("click", (0,))[0] == 1, cli)
check("look answer CLI: enter (not allowed without the step's press) refused", cli.get("enter") == 1, cli)
check("look, esc through the CLI: pressed once, screen re-checked, run goes on", st["state"] == "done"
      and pressed == ["esc"] and st["looks"][0]["outcome"] == "recovered" and st["looks"][0]["input"] == "esc"
      and "reached a after the look" in log and "store promo" in log and cli.get("esc") == 0,
      (st.get("looks"), pressed, log[-500:]))
pressed.clear()
out = os.path.join(work, "look-click")
answer_later(out, lambda req: write_answer(out, {"id": req["id"], "input": "click"}))
steps = [{"wait_for": "a", "timeout": 0.3, "click": [392, 367], "every": 5}]
ok, st, log, out, took = pilot_run("look-click", write_recipe("click", steps=steps), screens=[blank],
                                   after_input=blank, ui_shift=0, look_s=5)
check("look, the step's own click: clicked at its point, still missing -> fails, second shot saved",
      st["state"] == "failed" and clicked == [(392, 367)] and st["looks"][0]["outcome"] == "still_missing"
      and os.path.exists(os.path.join(out, "01-FAILED-after-look.png")), (clicked, st.get("looks")))
p = FakePilot("selftestgame", plain, os.path.join(work, "look-once"), "", None, {}, ui_shift=0, look_s=5)
check("look: not for other failures (a dialog that never showed, a recipe error)",
      p.look_on_miss({"dismiss_dialog": "x"}, gamepilot.Failed("checkpoint", "x")) is False
      and p.look_on_miss({"wait_for": "a"}, gamepilot.Failed("recipe", "x")) is False and not p.looked)
p.looked = True
t0 = time.time()
check("look: one per run (a second miss fails at once)", p.look_on_miss({"wait_for": "a"}, gamepilot.Failed("checkpoint", "x")) is False
      and time.time() - t0 < 0.5)
p.logf.close()

# a request left open by a pilot that was killed while it waited
def left_open(name, pid, deadline):
    out = os.path.join(work, name)
    os.makedirs(out, exist_ok=True)
    path = os.path.join(out, gamepilot.LOOK_REQUEST)
    gamepilot.write_json_atomic(path, {"id": f"3-{pid}-1", "state": "open", "allowed": ["esc"], "deadline": deadline})
    return path


hour = time.time() + 3600
path = left_open("stale-dead", child.pid, hour)                 # the child process of the environment test, gone
ok, st, log, out, _ = pilot_run("stale-dead", plain, screens=[base], ui_shift=0, look_s=5)
req = gamepilot.read_json_quiet(path)
check("look on: an open request of a pilot that is gone is closed at the start", ok and req["state"] == "closed"
      and req["outcome"] == "pilot_died" and "left open" in log and "looks" not in st, (req, log))
path = left_open("stale-late", os.getpid(), time.time() - 1)
pilot_run("stale-late", plain, screens=[base], ui_shift=0, look_s=5)
check("look on: an open request past its deadline is closed at the start",
      gamepilot.read_json_quiet(path)["state"] == "closed")
path = left_open("stale-alive", os.getpid(), hour)
pilot_run("stale-alive", plain, screens=[base], ui_shift=0, look_s=5)
check("look on: the request of a pilot that still waits is left alone", gamepilot.read_json_quiet(path)["state"] == "open")
path = left_open("stale-off", child.pid, hour)
pilot_run("stale-off", plain, screens=[base], ui_shift=0)
check("look off: request files are not touched", gamepilot.read_json_quiet(path)["state"] == "open")
sd = os.path.dirname(left_open("stale-cli", child.pid, time.time() - 1))
r = [subprocess.run([sys.executable, gp, "-", "look"] + a, capture_output=True, text=True).returncode
     for a in (["wait", sd, "--timeout", "0.6"], ["answer", sd, "esc"])]
check("look wait / answer: a request past its deadline is not open (exit 2 / 1)", r == [2, 1], r)

# look wait CLI
wd = os.path.join(work, "look-wait")
os.makedirs(wd, exist_ok=True)
r = subprocess.run([sys.executable, gp, "-", "look", "wait", wd, "--timeout", "0.6"], capture_output=True, text=True)
check("look wait: exit 2 after --timeout without a request", r.returncode == 2, r.stdout + r.stderr)
gamepilot.write_json_atomic(os.path.join(wd, "status.json"), {"state": "failed", "error": "x"})
r = subprocess.run([sys.executable, gp, "-", "look", "wait", wd, "--status", os.path.join(wd, "status.json")],
                   capture_output=True, text=True, timeout=30)
check("look wait: exit 1 once the pilot is no longer running", r.returncode == 1, r.stdout + r.stderr)
gamepilot.write_json_atomic(os.path.join(wd, gamepilot.LOOK_REQUEST), {"id": "r1", "state": "open", "allowed": ["esc"]})
r = subprocess.run([sys.executable, gp, "-", "look", "wait", wd, "--timeout", "5"], capture_output=True, text=True)
check("look wait: exit 0 with the open request printed", r.returncode == 0 and '"r1"' in r.stdout, r.stdout)
r = subprocess.run([sys.executable, gp, "-", "look", "wait", wd, "--timeout", "0.6", "--after", "r1"],
                   capture_output=True, text=True)
check("look wait --after: an answered request is not reported again", r.returncode == 2, r.stdout)

print(f"python: {fails} failure(s)")
sys.exit(1 if fails else 0)
