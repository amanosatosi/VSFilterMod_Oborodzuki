"""Render vector and decoration fixtures through CSRI, including fresh and sought instances."""
from concurrent.futures import ThreadPoolExecutor
import os
from pathlib import Path
import runpy
import sys


shared = runpy.run_path(".github/parallel/gradient-slide-direction.py")
CSRI, HEADER, rgb, script = (shared[name] for name in ("CSRI", "HEADER", "rgb", "script"))
TIMES = (0, 175, 500, 1000, 500, 175, 0)
RED, GREEN, BLUE, BLACK = (255, 0, 0), (0, 255, 0), (0, 0, 255), (0, 0, 0)
DRAW = r"\an7\pos(100,80)\bord0\shad0\c&H0000FF&\draw1"
RECT = "m 0 0 l 200 0 200 100 0 100"


def drawing(render):
    body = RECT + r"{\c&HFF0000&}m 45 25 l 155 25 155 75 45 75"
    frame = render(script(DRAW, body), [0])[0]
    assert (rgb(frame, 120, 100), rgb(frame, 200, 130), rgb(frame, 320, 130)) == (RED, BLUE, BLACK)
    assert render(script(DRAW, body.replace(r"\c", r"\draw1\p0\c")), [0])[0] == frame
    assert render(script(DRAW, body.replace(r"\c", r"\r\bord0\shad0\c")), [0])[0] == frame
    shifted = RECT.replace("m 0 0 l 200 0 200 100 0 100", "m -70 -10 l 130 -10 130 90 -70 90")
    assert render(script(DRAW, shifted), [0]) == render(script(DRAW, RECT), [0])

    outline = DRAW + r"\bord5\3c&H00FF00&\shad4\blur1"
    subtract = "m 45 25 l 155 25 155 75 45 75"
    hole = render(script(outline, RECT + " h" + subtract.replace(" l", " hl")), [0])[0]
    cut = render(script(outline, RECT + " k" + subtract.replace(" l", " kl")), [0])[0]
    assert rgb(hole, 200, 130) == rgb(cut, 200, 130) == BLACK
    assert rgb(hole, 146, 130)[1] > 100 and rgb(cut, 146, 130) == BLACK
    overlap = " hm 120 30 hl 120 90 170 90 170 30"
    frame = render(script(DRAW, RECT + " h" + subtract.replace(" l", " hl") + overlap), [0])[0]
    assert rgb(frame, 230, 125) == BLACK and rgb(frame, 275, 165) == RED
    self_cross = " hm 40 25 hl 160 75 40 75 160 25"
    frame = render(script(DRAW, RECT + self_cross), [0])[0]
    assert rgb(frame, 200, 110) == rgb(frame, 200, 150) == BLACK

    # Identical quadratic and cubic Béziers have exact integer control points.
    for clip in ("clip", "iclip"):
        bezier = rf"\{clip}(2,m 200 160 q 400 460 600 160 l 200 160)"
        cubic = rf"\{clip}(2,m 200 160 b 333.333333 360 466.666667 360 600 160 l 200 160)"
        q, c = (render(script(DRAW + shape, RECT), [0])[0] for shape in (bezier, cubic))
        assert (rgb(q, 200, 115), rgb(q, 200, 175)) == (rgb(c, 200, 115), rgb(c, 200, 175))
        assert rgb(q, 200, 115) != rgb(q, 200, 175)
        arc = rf"\{clip}(m 100 155 a 100 60 0 0 1 300 155 l 100 155)"
        a = render(script(DRAW + arc, RECT), [0])[0]
        assert rgb(a, 200, 110) != rgb(a, 200, 170)

    legacy = DRAW.replace(r"\draw1", r"\p1")
    mixed = RECT + r"{\p1\c&HFF0000&}" + RECT + r"{\p0}A"
    assert render(script(DRAW, mixed), [0]) != render(script(legacy, mixed), [0])


def decoration(render):
    tags = r"\an7\pos(75,70)\fs52\bord0\shad0\1a&HFF&\u1\ut8\uc&H00FF00&\ua&H00&"
    single = render(script(tags, "MMMMMMMM"), [0])[0]
    joined = render(script(tags, r"MMMM{\uc&H00FF00&}MMMM"), [0])[0]
    assert single == joined, "An internal paint boundary must not add an outline or move glyphs"
    zero = render(script(tags + r"\ut0", "MMMMMMMM"), [0])[0]
    assert not any(zero) and any(single)

    gradient = render(script(tags + r"\ugrd(0,&H0000FF&,&HFF0000&)", "MMMMMMMM"), [0])[0]
    solid = render(script(tags + r"\ugrd(0,&H0000FF&,&HFF0000&)\uc&H00FF00&", "MMMMMMMM"), [0])[0]
    assert gradient != single and solid == single
    without = render(script(tags, r"MMMMMM\NMM"), [0])[0]
    extended = render(script(tags + r"\ule1", r"MMMMMM\NMM"), [0])[0]
    assert extended != without

    metadata = "Dialogue: 0,0:00:00.00,0:00:05.00,Default,,0,0,0,OBRS,{\\ut(4+4)\\uc&H00FF00&\\ubord0}\n"
    inherited = r"\an7\pos(75,70)\fs52\bord8\shad0\1a&HFF&\u1\ua&H00&\ut0\ut"
    # A transparent glyph border lets the comparison isolate the independently painted band.
    inherited += r"\3a&HFF&"
    assert render(script(inherited, "MMMMMMMM", metadata), [0])[0] == single
    both = tags + r"\s1\st6\sc&HFF0000&\sa&H00&\ulayer2\slayer1\urnd4\upad(3,8)\t(0,1000,\st16\uy6)"
    frames = render(script(both, r"MMMM{\fnTimes New Roman\fs40}mmmm"), TIMES)
    assert frames[0] == frames[-1] and frames[2] == frames[-3]
    assert frames[0] != frames[3]


def combined():
    return (HEADER + "".join(
        f"Dialogue: {n},0:00:00.00,0:00:03.00,Default,,0,0,0,,"
        rf"{{\an7\pos({24 + 60*n},{24 + 18*n})\bord5\2bs8\3grd(iso,$white,$black)\2bgrd(osi,$black,$white)"
        rf"\t(0,1000,\2bs14\frz15)\draw1}}m 0 0 q 90 -45 180 0 a 90 30 0 0 1 0 0 "
        rf"km 60 4 kl 100 4 100 15 60 15{{\draw0\u1\ut4\uc&HFFFF00&\s1\st3\col1}}Text|{n}\NSize|13" + "\n"
        for n in range(8))).encode("utf-8-sig")


def main(path):
    render = CSRI(path).frames
    drawing(render)
    decoration(render)
    fixture = combined()
    expected = None
    for workers in (1, 2, 4, 6, 8):
        os.environ["OBORODZUKI_WORKERS"] = str(workers)
        frames = render(fixture, TIMES)
        assert any(frames[0]) and frames[0] != frames[3] and frames == frames[::-1], workers
        if expected is not None:
            assert frames == expected, workers
        expected = frames
    with ThreadPoolExecutor(2) as pool:
        for actual in pool.map(lambda _: render(fixture, (500, 175)), range(2)):
            assert actual == [expected[2], expected[1]]
    print("Modern vector, knockout, decoration, seeking and worker pixels passed")


if __name__ == "__main__":
    main(Path(sys.argv[1]))
