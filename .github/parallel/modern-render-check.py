"""Render vector and decoration fixtures through CSRI, including fresh and sought instances."""
from concurrent.futures import ThreadPoolExecutor
from contextlib import ExitStack
import ctypes as c
import os
from pathlib import Path
import runpy
import sys


shared = runpy.run_path(".github/parallel/gradient-slide-direction.py")
CSRI, HEADER, W, H, rgb, script = (shared[name] for name in ("CSRI", "HEADER", "W", "H", "rgb", "script"))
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
    mixed = RECT + r"{\p1\fshp80\c&HFF0000&}" + RECT + r"{\p0\fshp0}A"
    current = render(script(DRAW, mixed), [0])[0]
    ordinary = render(script(legacy, mixed), [0])[0]
    assert rgb(current, 260, 120) == RED and rgb(ordinary, 260, 120) == BLUE
    assert rgb(current, 340, 120) == rgb(ordinary, 340, 120) == BLUE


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


def rgba_frames(dll_path, data, times):
    dll = c.CDLL(str(dll_path.resolve()))

    def api(name, result, *args):
        function = getattr(dll, "ass_" + name)
        function.restype, function.argtypes = result, args
        return function

    p, i = c.c_void_p, c.c_int
    with ExitStack() as stack:
        library = api("library_init", p)()
        assert library
        stack.callback(api("library_done", None, p), library)
        renderer = api("renderer_init", p, p)(library)
        assert renderer
        stack.callback(api("renderer_done", None, p), renderer)
        track = api("read_memory", p, p, c.c_char_p, c.c_size_t, c.c_char_p)(library, data, len(data), None)
        assert track
        stack.callback(api("free_track", None, p), track)
        api("set_frame_size", None, p, i, i)(renderer, W, H)
        api("set_storage_size", None, p, i, i)(renderer, W, H)
        directwrite = 4
        api("set_fonts", None, p, c.c_char_p, c.c_char_p, i, c.c_char_p, i)(renderer, None, b"Arial", directwrite, None, 1)
        render = api("render_frame_rgba", p, p, p, c.c_longlong, p)
        composite = api("composite_images_bgra", i, p, p, i, i, c.c_ssize_t)
        free_images = api("free_images_rgba", None, p)
        rendered = []
        for ms in times:
            pixels = c.create_string_buffer(W * H * 4)
            images = render(renderer, track, ms, None)
            if images:
                try:
                    assert composite(images, pixels, W, H, W * 4) == 0
                finally:
                    free_images(images)
            rendered.append(pixels.raw)
        return rendered


def cross_renderer(oborodzuki, mangetsu):
    samples = (
        (script(DRAW, RECT + r"{\c&HFF0000&}m 45 25 l 155 25 155 75 45 75"),
         ((120, 100, RED), (200, 130, BLUE), (320, 130, BLACK))),
        (script(DRAW + r"\bord5\3c&H00FF00&", RECT + " hm 45 25 hl 155 25 155 75 45 75"),
         ((120, 100, RED), (146, 130, GREEN), (200, 130, BLACK))),
        (script(DRAW + r"\bord5\3c&H00FF00&\shad4\blur1", RECT + " km 45 25 kl 155 25 155 75 45 75"),
         ((120, 100, RED), (146, 130, BLACK), (200, 130, BLACK))),
    )
    for engine in (oborodzuki, mangetsu):
        for data, probes in samples:
            frame = engine(data, (0,))[0]
            for x, y, expected in probes:
                actual = rgb(frame, x, y)
                assert max(abs(a - b) for a, b in zip(actual, expected)) <= 2, (x, y, actual, expected)
        tags = r"\an7\pos(75,50)\fs52\bord0\shad0\1a&HFF&\u1\ut8\uc&H00FF00&\ua&H00&"
        normal = engine(script(tags, r"MMMMMM\NMM"), (0,))[0]
        extended = engine(script(tags + r"\ule1", r"MMMMMM\NMM"), (0,))[0]
        footprint = lambda pixels: sum(byte > 200 for byte in pixels[1::4])
        assert footprint(normal) > 0 and footprint(extended) > 1.25 * footprint(normal)
    print("CSRI and Mangetsu RGBA agree on interior vector pixels and multiline band extension")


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
    candidate = Path(sys.argv[1])
    if len(sys.argv) == 3:
        reference = Path(sys.argv[2])
        cross_renderer(CSRI(candidate).frames, lambda data, times: rgba_frames(reference, data, times))
    else:
        main(candidate)
