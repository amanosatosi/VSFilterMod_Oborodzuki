"""Byte-exact contour regressions and alternating same-runner trials."""
from concurrent.futures import ThreadPoolExecutor
from contextlib import ExitStack
import ctypes as c
import json
import os
from pathlib import Path
import runpy
import statistics
import sys

from contour_workloads import extra_fixtures
from scale_fixtures import scale_fixtures


measure = runpy.run_path(".github/parallel/contour-profile.py")["measure"]
open_renderer = runpy.run_path(".github/parallel/paired-frames.py")["open_renderer"]


def verify(paths, baseline, candidate):
    memcmp = c.CDLL("ucrtbase").memcmp
    memcmp.argtypes, memcmp.restype = (c.c_void_p, c.c_void_p, c.c_size_t), c.c_int

    for workers in (1, 2, 4, 6, 8):
        os.environ["OBORODZUKI_WORKERS"] = str(workers)
        for name, path in paths.items():
            data = path.read_bytes()
            if name == "integer-move":
                schedule = (1000, 1050, 1500, 2050, 4450, 4950, 1050, 4450)
            else:
                schedule = (1000, 1053, 1519, 2137, 3671, 4999, 1053, 2137)
            # The existing stress stays at its benchmark resolution. The
            # secondary cases exercise the same tags at a different PlayRes scale.
            w, h = (1920, 1080) if name == "parity-contour" else (960, 540)
            with ExitStack() as stack:
                old, old_pixels = open_renderer(stack, baseline, data, w, h)
                new, new_pixels = open_renderer(stack, candidate, data, w, h)
                for ms in schedule:
                    old(ms)
                    new(ms)
                    if memcmp(old_pixels, new_pixels, len(old_pixels)):
                        print(f"Mismatched bytes {sum(a != b for a, b in zip(old_pixels.raw, new_pixels.raw))}", flush=True)
                        raise RuntimeError(f"Baseline pixel mismatch in {name}, {ms} ms, {workers} workers")
                    if workers == 4 and ms in schedule[-2:]:
                        with ExitStack() as fresh:
                            direct, direct_pixels = open_renderer(fresh, candidate, data, w, h)
                            direct(ms)
                            if memcmp(direct_pixels, new_pixels, len(new_pixels)):
                                raise RuntimeError(f"Cached/fresh pixel mismatch in {name}, {ms} ms")
        print(f"Exact contour pixels match across the seek schedule at {workers} workers", flush=True)

    os.environ["OBORODZUKI_WORKERS"] = "4"
    with ExitStack() as stack, ThreadPoolExecutor(max_workers=2) as threads:
        instances = [open_renderer(stack, candidate, paths[case].read_bytes(), 960, 540)
                     for case in ("blur", "box-rings")]
        for ms in (1000, 2157, 3901, 1053, 2157):
            for result in threads.map(lambda item: item[0](ms), instances):
                assert result > 0
            for name, (_, actual) in zip(("blur", "box-rings"), instances):
                with ExitStack() as fresh:
                    direct, pixels = open_renderer(fresh, baseline, paths[name].read_bytes(), 960, 540)
                    direct(ms)
                    if memcmp(actual, pixels, len(pixels)):
                        raise RuntimeError(f"Concurrent renderer pixel mismatch in {name}, {ms} ms")


def benchmark(paths, host, baseline, candidate, root):
    rows = []
    settings = [(label, path, workers) for workers in (1, 2, 4)
                for label, path in (("baseline", baseline), ("candidate", candidate))]
    for name, fixture in paths.items():
        reference = None
        for trial in range(3):
            for label, dll, workers in (settings if trial % 2 == 0 else settings[::-1]):
                result = measure(host, dll, fixture, workers)
                if reference is None:
                    reference = result["hashes"]
                if reference != result["hashes"]:
                    raise RuntimeError(f"Benchmark RGB mismatch in {name}, {label}, {workers} workers")
                rows.append(dict(result, workload=name, renderer=label, workers=workers, trial=trial + 1))
                print(f"{name} {label} {workers} workers trial {trial + 1}: {result['avg_ms']:.3f} ms", flush=True)
        (root / "contour-trials.json").write_text(json.dumps(rows, indent=2), encoding="utf-8")

    lines = ["## Contour workload comparisons", "", "Median of three alternating-order trials per setting.", "",
             "| Workload | Renderer | Workers | Mean ms | Median ms | P95 ms | P99 ms | Worst ms | FPS | Peak MiB | CPU ms/frame | Speedup | Efficiency |",
             "| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |"]
    for name in paths:
        for label in ("baseline", "candidate"):
            samples = [s for s in rows if s["workload"] == name and s["renderer"] == label]
            single = statistics.median(s["avg_ms"] for s in samples if s["workers"] == 1)
            for workers in (1, 2, 4):
                selected = [s for s in samples if s["workers"] == workers]

                def med(key):
                    return statistics.median(s[key] for s in selected)

                speed = single / med("avg_ms")
                lines.append(f"| {name} | {label} | {workers} | {med('avg_ms'):.3f} | {med('median_ms'):.3f} | "
                             f"{med('p95_ms'):.3f} | {med('p99_ms'):.3f} | {med('worst_ms'):.3f} | {med('fps'):.1f} | "
                             f"{med('peak_working_set_bytes') / 2**20:.1f} | {med('cpu_ms') / med('frames'):.3f} | "
                             f"{speed:.2f}× | {speed / workers:.1%} |")
    report = "\n".join(lines) + "\n"
    print(report, flush=True)
    (root / "contour-summary.md").write_text(report, encoding="utf-8")
    with open(os.environ["GITHUB_STEP_SUMMARY"], "a", encoding="utf-8") as output:
        output.write(report)


if __name__ == "__main__":
    host, baseline, candidate, root = (Path(arg).resolve() for arg in sys.argv[1:5])
    root.mkdir(exist_ok=True, parents=True)
    scale_fixtures(Path(".github/ci/shared.ass"), root)
    paths = dict({"parity-contour": root / "parity-contour.ass"}, **extra_fixtures(root))
    if "--verify" in sys.argv:
        verify(paths, baseline, candidate)
    else:
        benchmark(paths, host, baseline, candidate, root)
