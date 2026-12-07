"""Compare CSRI and Mangetsu RGBA with paired geometry and paint controls."""
import argparse
import csv
import hashlib
import json
import os
from pathlib import Path
import re
import statistics
import subprocess

from contour_workloads import extra_fixtures
from scale_fixtures import scale_fixtures


WORKLOADS = (
    ("parity-contour", "ten-rings", "single-thickness"),
    ("paint", "wipes", "blur", "box-rings", "single-paint"),
    ("integer-move", "subpixel-move", "outer-thickness", "inner-thickness", "mixed-contour", "single-box"),
)
CONTROLS = ("solid", "numeric", "contour")
BASELINE = "baseline"
SETTINGS = [(renderer, workers) for workers in (1, 2, 4)
            for renderer in (BASELINE, "candidate")] + [("mangetsu", 1)]
PROFILE_SETTINGS = [(BASELINE, 1), ("candidate", 1), ("mangetsu", 1), (BASELINE, 4), ("candidate", 4)]
GRADIENT = re.compile(r"\\((?:[1-9]\d?)?bb(?:grd|ga)|[1-9]\d?b(?:pgrd|grd|ga)|[1-5](?:pgrd|grd|gra))\(([^()]*)\)")
DIRECTIONS = {"iso": "0", "osi": "180"}


def control(source, paint):
    if paint == "contour":
        return source

    def replace(match):
        name, arguments = match.groups()
        fields = arguments.split(",")
        positioned = name.endswith("pgrd")
        index = 4 if positioned else 0
        if paint == "numeric":
            fields[index] = DIRECTIONS.get(fields[index], fields[index])
            return "\\" + name + "(" + ",".join(fields) + ")"
        suffix = "a" if name.endswith(("ga", "gra")) else "c"
        channel = re.sub(r"(?:pgrd|grd|gra|ga)$", "", name)
        value = fields[index + 1]
        value = {"$white": "&HFFFFFF&", "$black": "&H000000&"}.get(value, value)
        return "\\" + channel + suffix + value

    value = GRADIENT.sub(replace, source)
    if paint == "numeric":
        return re.sub(r"\\grdsd(iso|osi)", lambda m: "\\grdsd" + DIRECTIONS[m[1]], value)
    value = re.sub(r"\\grdsd(?:iso|osi|-?[\d.]+)?|\\(?:[1-9]\d?)?(?:bb|b)?gr[da]s[\d.]*", "", value)
    # Some paint-only transforms become empty after removing the slide setup.
    return re.sub(r"\\t\([^\\()]*,\)", "", value)


def fixtures(root):
    root.mkdir(exist_ok=True, parents=True)
    scale_fixtures(Path(".github/ci/shared.ass"), root)
    paths = {"parity-contour": root / "parity-contour.ass", **extra_fixtures(root)}
    for name, source in (("single-thickness", "outer-thickness"), ("single-paint", "paint"), ("single-box", "box-rings")):
        base = paths[source].read_text(encoding="utf-8")
        header, first = base.split("Dialogue:", 1)
        paths[name] = root / f"{name}.ass"
        paths[name].write_text(header + "Dialogue:" + first.splitlines()[0].replace(r"\pos(250,120)", r"\pos(960,540)") + "\n",
                               encoding="utf-8")
    versions = {}
    for name, path in paths.items():
        original = path.read_text(encoding="utf-8")
        versions[name, "contour"] = path
        for paint in CONTROLS[:2]:
            output = root / f"{name}-{paint}.ass"
            output.write_text(control(original, paint), encoding="utf-8")
            versions[name, paint] = output
    return versions


def run(host, directory, renderer, workers, fixture, name, resolution, profiling):
    env = dict(os.environ, OBORODZUKI_BENCH_ITERATION="1")
    for variable in ("OBORODZUKI_BENCH_4K", "OBORODZUKI_BENCH_PORTABLE", "OBORODZUKI_BENCH_CONTOUR_FRAMES",
                     "OBORODZUKI_WORKERS", "OBORODZUKI_BENCH_STAGE_TIMING"):
        env.pop(variable, None)
    if renderer != "mangetsu":
        env["OBORODZUKI_WORKERS"] = str(workers)
    elif profiling:
        env["OBORODZUKI_BENCH_STAGE_TIMING"] = "1"
    if resolution == 2160:
        env["OBORODZUKI_BENCH_4K"] = "1"
    if name != "parity-contour" or resolution != 1080 or profiling:
        env["OBORODZUKI_BENCH_CONTOUR_FRAMES"] = "30"
    api = "rgba" if renderer == "mangetsu" else "csri"
    dll = directory / (f"comparison-{renderer}" + ("-profile" if profiling else "")) / "renderer.dll"
    mode = "contour-integer" if name == "integer-move" else "animation"
    result = subprocess.run([str(host.resolve()), api, str(dll.resolve()), str(fixture.resolve()), mode],
                            env=env, capture_output=True, text=True, timeout=900)
    if result.returncode:
        raise RuntimeError(f"{renderer} {name} {resolution}p exited with {result.returncode}: {result.stderr}")
    data = json.loads(result.stdout)
    if profiling and not data.get("profile"):
        raise RuntimeError(f"Missing instrumentation for {renderer}")
    return data


def collect(args):
    files = fixtures(args.output)
    names = ("parity-contour", "paint", "wipes", "blur", "outer-thickness", "inner-thickness", "ten-rings", "box-rings") \
        if args.profile else WORKLOADS[args.batch]
    paints = ("contour",) if args.profile else CONTROLS
    settings = PROFILE_SETTINGS if args.profile else SETTINGS
    rows = []
    for name in names:
        references = {}
        for trial in range(1 if args.profile else 3):
            # Rotate the renderer order, then reverse on the middle trial.
            order = settings[trial:] + settings[:trial]
            if trial % 2:
                order = order[::-1]
            for paint in paints[trial:] + paints[:trial]:
                fixture = files[name, paint]
                digest = hashlib.sha256(fixture.read_bytes()).hexdigest()
                for renderer, workers in order:
                    data = run(args.host, args.dlls, renderer, workers, fixture, name, args.resolution, args.profile)
                    key = paint, "mangetsu" if renderer == "mangetsu" else "oborodzuki"
                    # Each engine must stay deterministic. Compare the two CSRI
                    # revisions and every worker count with the same RGB hashes.
                    if references.setdefault(key, data["hashes"]) != data["hashes"] or data["hashes"][2] != data["hashes"][-1]:
                        raise RuntimeError(f"RGB mismatch after seek in {name}/{paint} {renderer} at {workers} workers")
                    directory = args.dlls / (f"comparison-{renderer}" + ("-profile" if args.profile else ""))
                    revision = json.loads((directory / "build.json").read_text(encoding="utf-8-sig"))["revision"]
                    rows.append(dict(data, workload=name, paint=paint, renderer=renderer, workers=workers,
                                     resolution=args.resolution, trial=trial + 1, sha=revision, fixture_sha256=digest))
                    print(f"{args.resolution}p {name}/{paint} {renderer} {workers}w trial {trial+1}: {data['avg_ms']:.3f} ms", flush=True)
                    if args.profile:
                        for stage in data["profile"]:
                            if stage["name"].startswith(("contour_", "rgba_")) and (stage["ns"] or stage["calls"]):
                                print(f"  {stage['name']} {stage['ns'] / (1e6 * data['frames']):.4f} ms/frame "
                                      f"({stage['calls']} calls in {data['frames']} frames)", flush=True)
            output = "profile-results.json" if args.profile else "comparison-trials.json"
            (args.output / output).write_text(json.dumps(rows, indent=2), encoding="utf-8")
        if not args.profile:
            for renderer in ("oborodzuki", "mangetsu"):
                if len({tuple(references[paint, renderer]) for paint in CONTROLS}) != len(CONTROLS):
                    raise RuntimeError(f"Paint controls produced indistinguishable output for {name} on {renderer}")


def summarise(root, output):
    output.mkdir(exist_ok=True, parents=True)
    rows = [row for path in sorted(root.rglob("comparison-trials.json"))
            for row in json.loads(path.read_text(encoding="utf-8"))]
    grouped = {}
    for row in rows:
        key = tuple(row[name] for name in ("resolution", "workload", "paint", "renderer", "workers"))
        grouped.setdefault(key, []).append(row)
    metrics = ("avg_ms", "median_ms", "p95_ms", "p99_ms", "worst_ms", "fps", "cpu_ms", "peak_working_set_bytes")
    medians = {key: {metric: statistics.median(values[metric] for values in samples) for metric in metrics}
               for key, samples in grouped.items()}
    expected = {(resolution, name, paint, engine, workers) for resolution in (1080, 2160)
                for group in WORKLOADS for name in group for paint in CONTROLS for engine, workers in SETTINGS}
    if set(grouped) != expected or any(len(trials) != 3 for trials in grouped.values()):
        raise RuntimeError(f"Comparison results incomplete: {len(grouped)} of {len(expected)} settings")
    with (output / "contour-comparison.csv").open("w", newline="", encoding="utf-8") as stream:
        writer = csv.writer(stream)
        writer.writerow(("resolution", "workload", "paint", "renderer", "workers", "renderer_sha", *metrics,
                         "numeric_minus_solid_ms", "contour_minus_numeric_ms", "speedup", "efficiency"))
        for key in sorted(medians):
            resolution, name, paint, renderer, workers = key
            modes = {mode: medians[resolution, name, mode, renderer, workers]["avg_ms"] for mode in CONTROLS}
            speedup = medians[resolution, name, paint, renderer, 1]["avg_ms"] / medians[key]["avg_ms"]
            writer.writerow((*key, grouped[key][0]["sha"], *(medians[key][metric] for metric in metrics),
                             modes["numeric"] - modes["solid"], modes["contour"] - modes["numeric"], speedup, speedup / workers))

    def avg(resolution, name, renderer, workers, paint="contour"):
        return medians[resolution, name, paint, renderer, workers]["avg_ms"]

    report = ["# Contour renderer comparison", "", "Timings are the median of three trials per setting. The signed increment is contour minus numeric paint."]
    for resolution in (1080, 2160):
        for single in (False, True):
            report += ["", f"## {resolution}p {'single-event' if single else 'multi-event'} contour latency", "",
                       "| Workload | Round 5 1w | Optimized 1w | Mangetsu RGBA | Round 5 4w | Optimized 4w | Optimized contour increment 1w | Mangetsu contour increment |",
                       "| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |"]
            for group in WORKLOADS:
                for name in group:
                    if name.startswith("single-") != single:
                        continue

                    before, after, rgba = (avg(resolution, name, engine, 1) for engine in (BASELINE, "candidate", "mangetsu"))
                    values = (before, after, rgba, avg(resolution, name, BASELINE, 4), avg(resolution, name, "candidate", 4),
                              after - avg(resolution, name, "candidate", 1, "numeric"),
                              rgba - avg(resolution, name, "mangetsu", 1, "numeric"))
                    report.append(f"| {name} | " + " | ".join(f"{value:.3f}" for value in values) + " |")
        report += ["", f"## {resolution}p paint controls and incremental cost, one worker", "",
                   "| Workload | Renderer | Solid ms | Numeric ms | Contour ms | Numeric − solid | Contour − numeric |",
                   "| --- | --- | ---: | ---: | ---: | ---: | ---: |"]
        for group in WORKLOADS:
            for name in group:
                for label in (BASELINE, "candidate", "mangetsu"):
                    solid, numeric, contour = (avg(resolution, name, label, 1, paint) for paint in CONTROLS)
                    report.append(f"| {name} | {label} | {solid:.3f} | {numeric:.3f} | {contour:.3f} | "
                                  f"{numeric - solid:+.3f} | {contour - numeric:+.3f} |")
        report += ["", f"## {resolution}p single-thread efficiency and maximum tested throughput", "",
                   "| Workload | Fastest model at one worker | Round 5 4w FPS | Optimized 4w FPS | Mangetsu FPS | Fastest tested model |",
                   "| --- | --- | ---: | ---: | ---: | --- |"]
        for group in WORKLOADS:
            for name in group:
                single = min((BASELINE, "candidate", "mangetsu"), key=lambda engine: avg(resolution, name, engine, 1))
                fps = {engine: medians[resolution, name, "contour", engine, workers]["fps"]
                       for engine, workers in ((BASELINE, 4), ("candidate", 4), ("mangetsu", 1))}
                best = max(fps, key=fps.get)
                report.append(f"| {name} | {single} | {fps[BASELINE]:.1f} | {fps['candidate']:.1f} | "
                              f"{fps['mangetsu']:.1f} | {best} |")
    report += ["", "The CSV includes solid, numeric, and contour latency distributions, FPS, CPU time per trial, memory, and worker efficiency. ",
               "Instrumented profile data is in the profile job artifact. The cache counters use different units across engines."]
    report = "\n".join(report) + "\n"
    (output / "contour-compare-summary.md").write_text(report, encoding="utf-8")
    print(report, flush=True)
    with open(os.environ["GITHUB_STEP_SUMMARY"], "a", encoding="utf-8") as summary:
        summary.write(report)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output", type=Path)
    parser.add_argument("--host", type=Path, default=Path("render-bench.exe"))
    parser.add_argument("--dlls", type=Path, default=Path("comparison-builds"))
    parser.add_argument("--resolution", type=int, choices=(1080, 2160), default=1080)
    parser.add_argument("--batch", type=int, choices=(0, 1, 2), default=0)
    parser.add_argument("--profile", action="store_true")
    parser.add_argument("--summarise", type=Path)
    arguments = parser.parse_args()
    if arguments.summarise:
        summarise(arguments.summarise, arguments.output)
    else:
        collect(arguments)
