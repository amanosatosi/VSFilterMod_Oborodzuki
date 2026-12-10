"""Same-runner drawing, decoration, and unchanged Round 5 contour workloads."""
import json
import os
from pathlib import Path
import statistics
import subprocess
import sys

from contour_workloads import extra_fixtures
from scale_fixtures import scale_fixtures


def workloads(source, root):
    scale_fixtures(source, root)
    header = source.read_text(encoding="utf-8").split("Dialogue:", 1)[0]
    cases = [(name, path, True, "contour-integer" if name == "integer-move" else "animation")
             for name, path in {"parity-contour": root / "parity-contour.ass", **extra_fixtures(root)}.items()]
    polygon = "m 0 0 l 380 0 380 130 0 130"
    curves = "m -20.5 4 q 170 -100 360.5 4 a 190 75 0 0 1 -20.5 4"
    hole = " hm 40 10 hl 140 10 140 55 40 55 hm 95 30 hl 190 30 190 70 95 70"
    knockout = " km 210 10 kq 265 -15 320 10 265 54 210 10"
    shape = r"\draw1\bord5\2bs9\3grd(iso,$white,$black)\2bgrd(osi,$black,$white)\t(0,4000,\2bs15\frz25)"
    band = (r"\u1\s1\ut200%\st3\upad(3,8)\urnd4\uc&H40FF40&\sbord0\sle1\ule1"
            r"\ugrd(0,$white,$black)\t(0,4000,\ut8\sy6\urnd7\sblur2)")
    for name, count, tags, body, baseline in (
        ("legacy-drawing", 8, r"\p1\bord5", polygon, True),
        ("ordinary-decorations", 8, r"\u1\s1", r"First line of text\NSecond line", True),
        ("modern-drawing", 1, shape, curves + hole + knockout, False),
        ("advanced-decorations", 1, band, r"First line of text\NSecond {\uc&HFF0000&}line", False),
        ("combined", 16, shape, curves + hole + knockout + r"{\draw0" + band + r"\col2}Type|value\NItem|count", False),
    ):
        fixture = root / f"{name}.ass"
        fixture.write_text(header + "".join(
            f"Dialogue: {n},0:00:01.00,0:00:05.00,Default,,0,0,0,,"
            rf"{{\an7\pos({220 + 82*(n % 8)},{140 + 112*(n % 6)}){tags}}}{body}" + "\n"
            for n in range(count)), encoding="utf-8")
        cases.append((name, fixture, baseline, "seek" if name in ("combined", "modern-drawing") else "animation"))
    return cases


def main(host, baseline, candidate, root):
    root.mkdir(parents=True, exist_ok=True)
    dlls = {"base": baseline, "candidate": candidate}
    cases = workloads(Path(".github/ci/shared.ass"), root)
    env = dict(os.environ, OBORODZUKI_BENCH_ITERATION="1")
    samples = []
    for name, fixture, comparable, mode in cases:
        for height in ((1080, 2160) if name in {"legacy-drawing", "ordinary-decorations", "modern-drawing",
                                              "advanced-decorations", "combined"} else (1080,)):
            if height == 2160:
                env["OBORODZUKI_BENCH_4K"] = "1"
            else:
                env.pop("OBORODZUKI_BENCH_4K", None)
            settings = [(side, workers) for workers in (1, 2, 4) for side in dlls if comparable or side == "candidate"]
            expected = None
            for trial in range(3):
                for side, workers in (settings if trial % 2 == 0 else settings[::-1]):
                    env["OBORODZUKI_WORKERS"] = str(workers)
                    print(f"{name} {height}p {side} {workers} workers trial {trial + 1}", flush=True)
                    result = subprocess.run([host, "csri", dlls[side], fixture, mode], env=env, timeout=210,
                                            encoding="utf-8", capture_output=True, check=True)
                    record = json.loads(result.stdout)
                    reference = expected if expected is not None else record["hashes"]
                    mismatches = sum(a != b for a, b in zip(reference, record["hashes"], strict=True))
                    expected = reference
                    samples.append(dict(record, name=name, height=height, revision=side, workers=workers,
                                        trial=trial + 1, mismatches=mismatches))
                    if mismatches:
                        (root / "trials.json").write_text(json.dumps(samples, indent=2), encoding="utf-8")
                        raise RuntimeError(f"{name} {height}p {side} {workers} workers differs on {mismatches} sampled frames")
            (root / "trials.json").write_text(json.dumps(samples, indent=2), encoding="utf-8")

    lines = ["## Drawings, decorations, and Round 5 contour controls", "",
             "Three alternating trials. New syntax uses candidate measurements. Shared workloads require identical sampled pixels.", "",
             "| Workload | Height | Revision | Workers | Mean ms | Median ms | P95 ms | P99 ms | FPS | Peak MiB | Speedup | Pixel mismatches |",
             "|---|---:|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|"]
    names = dict.fromkeys((r["name"], r["height"], r["revision"], r["workers"]) for r in samples)
    for name, height, side, workers in names:
        selected = [r for r in samples if (r["name"], r["height"], r["revision"], r["workers"]) == (name, height, side, workers)]
        one = [r["avg_ms"] for r in samples if (r["name"], r["height"], r["revision"], r["workers"]) == (name, height, side, 1)]
        mean, median, p95, p99, fps, peak = (statistics.median(r[key] for r in selected)
            for key in ("avg_ms", "median_ms", "p95_ms", "p99_ms", "fps", "peak_working_set_bytes"))
        lines.append(f"| {name} | {height} | {side} | {workers} | {mean:.3f} | {median:.3f} | {p95:.3f} | "
                     f"{p99:.3f} | {fps:.1f} | {peak / 2**20:.1f} | {statistics.median(one) / mean:.2f}× | 0 |")
    report = "\n".join(lines) + "\n"
    (root / "summary.md").write_text(report, encoding="utf-8")
    with open(os.environ["GITHUB_STEP_SUMMARY"], "a", encoding="utf-8") as output:
        output.write(report)


if __name__ == "__main__":
    main(*(Path(value).resolve() for value in sys.argv[1:]))
