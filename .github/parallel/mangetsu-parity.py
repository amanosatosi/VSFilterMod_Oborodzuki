"""CSRI rendering regressions for the Round 5 overrides."""
import os
from pathlib import Path
import runpy
import sys


shared = runpy.run_path(".github/parallel/gradient-slide-direction.py")
CSRI, HEADER, DRAW, RECT, W, rgb, script = (
    shared[name] for name in ("CSRI", "HEADER", "DRAW", "RECT", "W", "rgb", "script")
)
TIMES = [0, 250, 500, 1000, 1600, 2200, 500, 0]


def event(tags, text, *, start="0:00:00.00", end="0:00:05.00", actor="Nene", effect="", layer=0):
    return f"Dialogue: {layer},{start},{end},Default,{actor},0,0,0,{effect},{{{tags}}}{text}\n"


def track(*events):
    return (HEADER + "".join(events)).encode("utf-8-sig")


def rows(frame, top, bottom):
    return frame[4 * W * top:4 * W * bottom]


def clips(render):
    for name in ("clip", "iclip"):
        for source, direct in (
            (f"\\{name}(140,120,260,180)", f"\\{name}(120,120,300,210)"),
            (f"\\{name}(m 140 120 l 260 120 260 180 140 180)",
             f"\\{name}(m 120 120 l 300 120 300 210 120 210)"),
            (f"\\{name}(2,m 280 240 l 520 240 520 360 280 360)",
             f"\\{name}(2,m 240 240 l 600 240 600 420 240 420)"),
        ):
            transformed = DRAW + source + r"\clips100+25\clips~+25\clippos(10,15)"
            assert render(script(transformed), [0]) == render(script(DRAW + direct), [0]), source
    base = DRAW + r"\clip(140,120,260,180)"
    frames = render(script(base + r"\t(0,1000,\clips200)"), TIMES)
    assert frames[0] == frames[-1] == render(script(base), [0])[0]
    assert frames[2] == frames[-2] == render(script(base + r"\clips150"), [0])[0]
    assert frames[3] == render(script(base + r"\clips200"), [0])[0]


def furigana(render):
    for orientation in ("", r"\vert1"):
        base = r"\an5\pos(320,180)\bord0\shad0\fs56\fscx125\fscy80" + orientation
        for text in ("<日本|にほん>", "<မြန်မာ||စာ>", "<日本|にほん|ニホン>"):
            def fixture(tags, times=TIMES, metadata=""):
                return render(script(base + tags, text, metadata), times)

            margin = fixture(r"\furim(8.5,14)")
            assert margin == fixture(r"\furipos(20,30)\furim(8.5,14)")
            assert margin == fixture(r"\furim(8.5,14)\furipos(20,30)")
            assert margin == fixture(r"\furim(10,7)\furim(~-1.5,7*2)")
            native = fixture("")
            manual = fixture(r"\furipos(20,30)")
            assert native != margin and native != manual
            assert native == fixture(r"\furipos(20,30)\furim(0,0)")
            assert manual == fixture(r"\furipos(20,30)\furim(8,14)\furim()")
            metadata = event(r"\furim(8.5,14)", "", actor="", effect="OBRS")
            assert margin == fixture(r"\furipos(20,30)\furim()", metadata=metadata)
            animated = fixture(r"\furipos(20,30)\t(0,1000,\furim(17,28))")
            assert animated[0] == manual[0] and animated[2] == margin[2] == animated[-2]


def contours(render):
    base = DRAW + r"\bord18\1c&H101010&"
    for target, tags, body in (
        (r"\3grd", base, RECT),
        (r"\2bgrd", base + r"\2bs14", RECT),
        (r"\bbgrd", r"\an5\pos(320,180)\fs56\bs4\boxp16\bbs18", "MMMM"),
    ):
        red, blue = "&H0000FF&", "&HFF0000&"
        inside = render(script(tags + f"{target}(iso,{red},{blue})", body), [0])[0]
        outside = render(script(tags + f"{target}(osi,{red},{blue})", body), [0])[0]
        assert inside != outside, target
        if target == r"\3grd":
            for x in (84, 96, 304, 316):
                assert all(abs(a - b) <= 2 for a, b in zip(rgb(inside, x, 150), reversed(rgb(outside, x, 150)))), x
            assert rgb(inside, 96, 150)[0] > rgb(inside, 84, 150)[0]
        before = tags + f"{target}(iso,{red},{blue})"
        target_paint = f"{target}(90,{blue},{red})"
        after = render(script(tags + target_paint, body), [1000])[0]
        for direction in ("iso", "osi", "180", ""):
            setting = rf"\grdsd{direction}" if direction else ""
            wipe = before + rf"\grds0{setting}\t(0,1000,{target_paint})"
            frames = render(script(wipe, body), TIMES)
            assert frames[0] == inside and frames[3] == after and frames[2] == frames[-2], (target, direction)
            assert frames[2] != inside and frames[2] != after, (target, direction)
    alpha = base + r"\3c&HFFFFFF&\3gra(iso,&H00&,&HFF&)"
    frame = render(script(alpha), [0])[0]
    assert rgb(frame, 96, 150)[0] > rgb(frame, 84, 150)[0]
    inherited = event(r"\3grd(iso,bad-value,&HFFFFFF&)\3grd(iso,$white,$black)\3grd(osi,$white,$black)",
                      "", actor="", effect="OBRS")
    assert render(script(base, metadata=inherited), [0]) == render(script(base + r"\3grd(iso,$white,$black)"), [0])
    paint = DRAW + r"\1grd(0,$white,$black)"
    assert render(script(paint), [0]) == render(script(paint + r"\1vc(&H00&,bad-value,&H00&, &H00&)"), [0])


def columns(render):
    first = r"\an7\pos(25,30)\fs34\bord0\shad0\col10"
    second = r"\an7\pos(25,180)\fs34\bord0\shad0\col10"
    first_event = event(first, r"HP|{\colsp3}77\NMP||9{\col0}")
    longer = event(second, "A much wider label|00", start="0:00:00.40", end="0:00:02.00")
    frames = render(track(first_event, longer), TIMES)
    assert rows(frames[0], 0, 170) == rows(frames[5], 0, 170)
    assert rows(frames[0], 0, 170) != rows(frames[2], 0, 170)
    assert frames[2] == frames[-2] and frames[0] == frames[-1]
    other = longer.replace(r"\col10", r"\col9")
    independent = render(track(first_event, other), TIMES)
    assert rows(independent[0], 0, 170) == rows(independent[2], 0, 170)


def vertical_stopper(render):
    base = r"\an5\pos(320,180)\bord0\shad0\fs48"
    def frames(tags, text):
        return render(script(base + tags, text), TIMES)

    def bounds(frame):
        points = [(i % W, i // W) for i in range(len(frame) // 4)
                  if any(frame[4*i:4*i+3])]
        assert points, "VTS fixture rendered no ink"
        xs, ys = zip(*points)
        return max(xs) - min(xs), max(ys) - min(ys)

    stopped = frames(r"\vert1\vtype2\vts1", "AB|CD")
    ordinary = frames(r"\vert1\vtype2", "ABCD")
    w, h = bounds(stopped[0])
    ow, oh = bounds(ordinary[0])
    assert w > ow and h < oh, "VTS did not compact horizontal groups"
    assert stopped == frames(r"\vert1\vtype2\vts1", r"AB{\vts0\vts1}CD")
    assert stopped == frames(r"\vert1\vtype2\vts1", "||AB||CD||")
    assert stopped[0] == stopped[-1] and stopped[2] == stopped[-2]
    assert frames(r"\vert1", r"A{\vts1}BC{\vts0}D") != frames(r"\vert1", "ABCD")
    assert frames(r"\vert0\vts1", "A|B") == frames("", "A|B")
    assert frames(r"\vert1\t(0,1000,\vts1)", "AB") == frames(r"\vert1", "AB")
    assert bounds(frames(r"\vert1\vts1", r"A\|B")[0])[0] > bounds(frames(r"\vert1\vts1", "A|B")[0])[0]
    for text in ("Son|Goku", "မြန်မာ|နိုင်ငံ", r"AB|CD\NEF", "<日本|にほん>|TV"):
        assert all(any(frame) for frame in frames(r"\vert1\vts1", text))


def main(path):
    render = CSRI(path).frames
    for check in (clips, furigana, contours, columns, vertical_stopper):
        check(render)
        print(f"CSRI {check.__name__} passed", flush=True)
    base = DRAW + r"\jitter(9,9,5,5,70,21)"
    assert render(script(base + r"\jitter0"), TIMES) == render(script(DRAW), TIMES)
    assert render(script(base + r"\jitter()"), TIMES) == render(script(DRAW), TIMES)
    combined = track(*(event(
        rf"\an7\pos({35 + index % 4 * 145},{40 + index // 4 * 135})\fs30\bord8"
        r"\3grd(iso,$white,$black)\3gras4\grdsdosi\t(0,1000,\bord12\3gra(iso,&H40&,&H00&))"
        r"\furim(2,8)\clip(0,0,630,350)\clips105",
        "<日本|にほん> မြန်မာ", layer=index) for index in range(8)))
    reference = None
    for workers in (1, 2, 4, 6, 8):
        os.environ["OBORODZUKI_WORKERS"] = str(workers)
        result = render(combined, TIMES)
        assert reference is None or result == reference, workers
        reference = result
    print("CSRI jitter resets and combined-feature worker determinism passed.", flush=True)


if __name__ == "__main__":
    main(Path(sys.argv[1]))
