"""Profile the original two-ring scene with the existing CSRI benchmark host."""
import json
import os
from pathlib import Path
import subprocess
import sys

from scale_fixtures import scale_fixtures


def measure(host, dll, fixture, workers):
    environment = dict(os.environ, OBORODZUKI_WORKERS=str(workers), OBORODZUKI_BENCH_ITERATION="1")
    result = subprocess.run([str(host), "csri", str(dll), str(fixture), "animation"],
                            env=environment, check=True, capture_output=True, text=True, timeout=600)
    return json.loads(result.stdout)


def main(host, root, dlls):
    root.mkdir(exist_ok=True, parents=True)
    scale_fixtures(Path(".github/ci/shared.ass"), root)
    fixture = root / "parity-contour.ass"
    records = []
    for dll in dlls:
        for workers in (1, 2, 4):
            result = measure(host, dll, fixture, workers)
            records.append(dict(result, workers=workers, renderer=str(dll)))
            stages = {s["name"]: s for s in result["profile"]}
            if not stages["contour_field"]["calls"]:
                raise RuntimeError("Profile did not capture contour builds")
            print(f"{dll} at {workers} workers, {result['frames']} frames, {result['avg_ms']:.3f} ms/frame", flush=True)
            for stage in [s for s in stages.values() if s["name"].startswith("contour_")]:
                print(f"{stage['name']} {stage['ns'] / (1e6 * result['frames']):.4f} CPU ms/frame, {stage['calls']} calls", flush=True)
    (root / "contour-profile.json").write_text(json.dumps(records, indent=2), encoding="utf-8")


if __name__ == "__main__":
    host, root, *dlls = map(lambda value: Path(value).resolve(), sys.argv[1:])
    main(host, root, dlls)
