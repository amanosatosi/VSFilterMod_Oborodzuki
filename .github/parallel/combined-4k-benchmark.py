"""Profile and compare the original combined 4K fixture on one runner."""
from contextlib import ExitStack
import ctypes as c
import hashlib
import json
import os
from pathlib import Path
import runpy
import statistics
import subprocess
import sys


workloads = runpy.run_path(".github/parallel/modern-parity-benchmark.py")["workloads"]
open_renderer = runpy.run_path(".github/parallel/paired-frames.py")["open_renderer"]
TIMES = tuple(1000 + i * 1879 % 4000 for i in range(120))
SEEKS = (1000, 3879, 1500, 3200, 4987, 2463, 1500, 1000)


def verify(baseline, candidate, fixture, alpha_fixture, output):
    memcmp = c.CDLL("ucrtbase").memcmp
    memcmp.argtypes = c.c_void_p, c.c_void_p, c.c_size_t
    memcmp.restype = c.c_int
    scenarios = [(fixture, 4, TIMES), (fixture, 1, SEEKS), (fixture, 2, SEEKS),
                 (fixture, 6, SEEKS), (fixture, 8, SEEKS), (alpha_fixture, 4, SEEKS)]
    size = 3840 * 2160 * 4
    pattern = bytes(range(256)) * (size // 256)
    counts = []
    for path, workers, times in scenarios:
        os.environ["OBORODZUKI_WORKERS"] = str(workers)
        with ExitStack() as stack:
            source = path.read_bytes()
            # Prepare each destination independently on both solid and nonzero backgrounds.
            # open_renderer clears before painting, so use its optional background argument.
            old, old_buffer = open_renderer(stack, baseline, source, 3840, 2160)
            new, new_buffer = open_renderer(stack, candidate, source, 3840, 2160)
            backgrounds = (None,) if times is TIMES else (pattern,)
            for background in backgrounds:
                for ms in times:
                    old(ms, background)
                    new(ms, background)
                    if memcmp(old_buffer, new_buffer, size):
                        raise RuntimeError(f"BGRX byte mismatch in {path.stem} at {ms} ms with {workers} workers")
            counts.append({"workload": path.stem, "workers": workers, "exact_frames": len(times), "mismatches": 0})
            print(f"{path.stem}: {len(times)} byte-exact frames at {workers} workers", flush=True)
    (output / "pixel-check.json").write_text(json.dumps(counts, indent=2), encoding="utf-8")


def measure(host, dll, fixture, mode, height, frames=None):
    env = dict(os.environ, OBORODZUKI_WORKERS="4", OBORODZUKI_BENCH_ITERATION="1")
    if height == 2160:
        env["OBORODZUKI_BENCH_4K"] = "1"
    else:
        env.pop("OBORODZUKI_BENCH_4K", None)
    env.pop("OBORODZUKI_BENCH_CONTOUR_FRAMES", None)
    if frames is not None:
        env["OBORODZUKI_BENCH_CONTOUR_FRAMES"] = str(frames)
    data = subprocess.run([host, "csri", dll, fixture, mode], env=env, timeout=240,
                          check=True, capture_output=True, text=True)
    return json.loads(data.stdout)


def main(host, baseline, candidate, baseline_profile, candidate_profile, output):
    output.mkdir(parents=True, exist_ok=True)
    fixtures = {name: (path, mode) for name, path, _, mode in workloads(Path(".github/ci/shared.ass"), output)}
    combined, mode = fixtures["combined"]
    alpha_fixture = output / "combined-alpha-and-clip.ass"
    alpha_fixture.write_bytes(combined.read_bytes().replace(
        rb"\2bgrd(osi,$black,$white)",
        rb"\2bgrd(osi,$black,$white)\3gra(osi,&H20&,&H90&)\2bga(iso,&H50&,&H05&)\clip(250,210,1000,520)",
    ))
    verify(baseline, candidate, combined, alpha_fixture, output)

    releases = (("baseline", baseline), ("candidate", candidate))
    runs = []
    for name, height in (("combined", 2160), ("combined", 1080), ("legacy-drawing", 2160), ("parity-contour", 1080)):
        path, schedule = fixtures[name]
        for trial in range(3):
            for side, dll in releases if trial % 2 == 0 else releases[::-1]:
                row = measure(host, dll, path, schedule, height)
                print(f"{name} {height}p {side} trial {trial + 1}: {row['avg_ms']:.3f} ms", flush=True)
                runs.append(dict(row, workload=name, height=height, revision=side, trial=trial + 1))
                (output / "trials.json").write_text(json.dumps(runs, indent=2), encoding="utf-8")
        assert all(row["hashes"] == runs[-1]["hashes"] for row in runs if row["workload"] == name and row["height"] == height)

    profiles = {side: measure(host, dll, combined, mode, 2160, 30) for side, dll in
                (("baseline", baseline_profile), ("candidate", candidate_profile))}
    for side, value in profiles.items():
        assert any(stage["name"] == "contour_horizontal" and stage["calls"] > 0 for stage in value["profile"]), side
    (output / "profile.json").write_text(json.dumps(profiles, indent=2), encoding="utf-8")

    summary = ["## Combined drawing, decoration and contour benchmark", "",
               f"Original fixture SHA-256 `{hashlib.sha256(combined.read_bytes()).hexdigest()}`. Four workers. Three alternating release trials.",
               "", "| Workload | Height | Revision | Mean ms | Median ms | P95 ms | P99 ms | Worst ms | FPS | CPU ms/frame | Peak MiB |",
               "|---|---:|---|---:|---:|---:|---:|---:|---:|---:|---:|"]
    for name, height, side in dict.fromkeys((r["workload"], r["height"], r["revision"]) for r in runs):
        selected = [r for r in runs if (r["workload"], r["height"], r["revision"]) == (name, height, side)]

        def median(key):
            return statistics.median(r[key] for r in selected)

        summary.append(f"| {name} | {height} | {side} | {median('avg_ms'):.3f} | {median('median_ms'):.3f} | "
                       f"{median('p95_ms'):.3f} | {median('p99_ms'):.3f} | {median('worst_ms'):.3f} | "
                       f"{median('fps'):.2f} | {median('cpu_ms') / median('frames'):.2f} | "
                       f"{median('peak_working_set_bytes') / 2**20:.2f} |")
    summary += ["", "### Instrumented 4K stage times", "",
                "These times sum the measured intervals across workers. Primary timings use release DLLs.", "",
                "| Stage | Baseline ms/frame | Candidate ms/frame |", "|---|---:|---:|"]
    stages = {side: {p["name"]: p["ns"] / (1e6 * record["frames"]) for p in record["profile"]}
              for side, record in profiles.items()}
    for key in sorted(stages["baseline"], key=stages["baseline"].get, reverse=True):
        before, after = stages["baseline"][key], stages["candidate"][key]
        if before or after:
            summary.append(f"| {key} | {before:.3f} | {after:.3f} |")
    result = "\n".join(summary) + "\n"
    print(result, flush=True)
    (output / "summary.md").write_text(result, encoding="utf-8")
    if os.environ.get("GITHUB_STEP_SUMMARY"):
        with open(os.environ["GITHUB_STEP_SUMMARY"], "a", encoding="utf-8") as file:
            file.write(result)


if __name__ == "__main__":
    main(*(Path(value).resolve() for value in sys.argv[1:]))
