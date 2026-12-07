"""Profile the original two-ring scene with the existing CSRI benchmark host."""
import json
import os
from pathlib import Path
import subprocess
import sys

from scale_fixtures import scale_fixtures


def measure(host, dll, fixture, workers):
    environment = dict(os.environ, OBORODZUKI_WORKERS=str(workers), OBORODZUKI_BENCH_ITERATION="1")
    mode = "contour-integer" if fixture.stem == "integer-move" else "animation"
    result = subprocess.run([str(host), "csri", str(dll), str(fixture), mode],
                            env=environment, check=True, capture_output=True, text=True, timeout=600)
    return json.loads(result.stdout)


def main(host, root, dlls):
    root.mkdir(exist_ok=True, parents=True)
    scale_fixtures(Path(".github/ci/shared.ass"), root)
    fixtures = [root / "parity-contour.ass"]
    if len(dlls) > 1:
        from contour_workloads import extra_fixtures
        extra = extra_fixtures(root)
        fixtures += [extra[name] for name in ("paint", "ten-rings")]
    records = []
    for fixture in fixtures:
        for workers in (1, 2, 4):
            for dll in dlls:
                result = measure(host, dll, fixture, workers)
                records.append(dict(result, workers=workers, renderer=dll.parent.name, workload=fixture.stem))
                stages = {s["name"]: s for s in result["profile"]}
                if not (stages["contour_field"]["calls"] or stages["contour_field_hit"]["calls"]):
                    raise RuntimeError("Profile did not capture contour cache activity")
                print(f"{fixture.stem}, {dll.parent.name}, {workers} workers, {result['frames']} frames, "
                      f"{result['avg_ms']:.3f} wall ms/frame", flush=True)
                for stage in [s for s in stages.values() if s["name"].startswith("contour_")]:
                    print(f"{stage['name']} {stage['ns'] / (1e6 * result['frames']):.4f} CPU ms/frame, {stage['calls']} calls", flush=True)
    (root / "contour-profile.json").write_text(json.dumps(records, indent=2), encoding="utf-8")


if __name__ == "__main__":
    host, root, *dlls = map(lambda value: Path(value).resolve(), sys.argv[1:])
    main(host, root, dlls)
