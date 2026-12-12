"""从原始样本独立计算三方统计，避免依赖 PowerShell 中的聚合实现。"""
import argparse
import json
import math
import re
from collections import defaultdict
from pathlib import Path


def read(path):
    return json.loads(path.read_text(encoding="utf-8-sig"))


def quantile(values, p):
    values = sorted(values)
    index = (len(values) - 1) * p
    lo = int(index)
    hi = min(lo + 1, len(values) - 1)
    return round(values[lo] + (values[hi] - values[lo]) * (index - lo), 3)


def stats(values):
    return {"n": len(values), "p50": quantile(values, .5),
            "p95": quantile(values, .95), "max": round(max(values), 3)}


def disk_summary(directory, ready_directory):
    """验证同机大文件实验采样完整性；不把预热或空白帧算进 P95。"""
    env = read(directory / "environment.json")
    memory_raw = read(directory / "memory-raw.json")
    ready_env = read(ready_directory / "environment.json")
    ready_runs = ready_env["readyRuns"]
    ready_raw = read(ready_directory / "ready-raw.json")
    assert all(env[k] == ready_env[k] for k in ("project", "qt", "rust", "winc"))
    apps = ("Qt", "Rust", "Winc")
    scenarios = {"project": 0, "plain32": 32 << 20, "plain128": 128 << 20}
    assert len({row["dpi"] for row in memory_raw + ready_raw}) == 1
    assert len(memory_raw) == len(apps) * len(scenarios) * env["memoryRuns"]
    assert len(ready_raw) == len(apps) * (ready_runs + 1)
    result = {"environment": env, "readyEnvironment": ready_env, "ready": {}, "memory": {}, "dpi": ready_raw[0]["dpi"]}
    for app in apps:
        samples = [row for row in ready_raw if row["app"] == app]
        assert len(samples) == ready_runs + 1
        assert {row["round"] for row in samples} == set(range(ready_runs + 1))
        assert all(row["bands"] >= 4 for row in samples)
        samples = [row for row in samples if row["round"] > 0]
        result["ready"][app] = {}
        for field in ("bodyVisibleMs", "windowVisibleMs"):
            values = sorted(row[field] for row in samples)
            result["ready"][app][field] = dict(
                stats(values), p95=round(values[math.ceil(.95 * len(values)) - 1], 3))
    for scenario, size in scenarios.items():
        result["memory"][scenario] = {}
        for app in apps:
            rows = [row for row in memory_raw if row["app"] == app and row["scenario"] == scenario]
            assert len(rows) == env["memoryRuns"]
            assert {row["round"] for row in rows} == set(range(1, env["memoryRuns"] + 1))
            assert all(row["bytes"] == size and (row["width"], row["height"]) == (2112, 1320)
                       for row in rows)
            if size and app != "Winc":
                assert all(row["contentLengthVerifiedMs"] is not None for row in rows)
            keys = [key for key in rows[0] if key.endswith("MiB")]
            result["memory"][scenario][app] = {
                key: stats([row[key] for row in rows]) for key in keys}
    return result


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--startup", type=Path)
    parser.add_argument("--memory", type=Path)
    parser.add_argument("--trace", type=Path)
    parser.add_argument("--disk", type=Path)
    parser.add_argument("--disk-ready", type=Path)
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    if not any((args.startup, args.memory, args.trace, args.disk)):
        parser.error("请指定原始样本目录")
    if args.disk_ready and not args.disk:
        parser.error("--disk-ready 需与 --disk 一起使用")
    result = {}
    if args.disk:
        result["disk"] = disk_summary(args.disk, args.disk_ready or args.disk)
    if args.startup:
        raw = read(args.startup / "startup-raw.json")
        runs = read(args.startup / "environment.json")["runs"]
        assert len(raw) == 6 * (runs + 1), "启动样本不完整"
        summary = []
        all_geometry = set()
        for phase in ("project", "file"):
            for app in ("Qt", "Rust", "Winc"):
                samples = [r for r in raw if r["round"] > 0 and r["app"] == app and r["phase"] == phase]
                assert len(samples) == runs and {r["round"] for r in samples} == set(range(1, runs + 1)), (app, phase)
                geometry = {(r["initialWidth"], r["initialHeight"], r["dpi"]) for r in samples}
                assert len(geometry) == 1, geometry
                all_geometry.update(geometry)
                summary.append({"app": app, "phase": phase, "visibleMs": stats([r["visibleMs"] for r in samples]),
                                "geometry": list(geometry)})
        assert len(all_geometry) == 1, all_geometry
        width, height, dpi = all_geometry.pop()
        assert (width, height) == (round(1408 * dpi / 96), round(880 * dpi / 96)), (width, height, dpi)
        result["startup"] = summary
    if args.memory:
        raw = read(args.memory / "memory-raw.json")
        env = read(args.memory / "environment.json")
        runs = env["memoryRuns"]
        scenarios = env.get("memoryCases") or ("project", "cpp", "plain8", "plain32", "plain128", "long8")
        assert len({r["dpi"] for r in raw}) == 1, "内存样本 DPI 不一致"
        groups = defaultdict(list)
        for row in raw:
            groups[(row["scenario"], row["app"])].append(row)
        expected = {(scenario, app) for scenario in scenarios for app in ("Qt", "Rust", "Winc")}
        assert set(groups) == expected, (set(groups) - expected, expected - set(groups))
        summary = []
        for (scenario, app), rows in groups.items():
            assert len(rows) == runs, (scenario, app, len(rows))
            assert {r["round"] for r in rows} == set(range(1, runs + 1)), (scenario, app)
            assert {(r["width"], r["height"]) for r in rows} == {(2112, 1320)}, (scenario, app)
            assert len({r["bytes"] for r in rows}) == 1, (scenario, app)
            numeric = [key for key in rows[0] if key.endswith("MiB") or key in ("rootCpuMs", "threads", "handles")]
            record = {"app": app, "scenario": scenario, "n": len(rows), "bytes": rows[0]["bytes"]}
            for key in numeric:
                record[key] = stats([r[key] for r in rows])
            record["processNames"] = sorted({p["name"] for row in rows for p in row["processes"]})
            intervals = []
            for row in rows:
                curve = read(args.memory / row["curveFile"])
                owned = [r for r in curve if r["pid"] == row["pid"]]
                intervals.extend(b["ms"] - a["ms"] for a, b in zip(owned, owned[1:]))
            record["actualSamplingIntervalMs"] = stats(intervals)
            summary.append(record)
        result["memory"] = summary
    if args.trace:
        raw = read(args.trace / "trace-raw.json")
        assert len(raw) == 40 and {(r["phase"], r["round"]) for r in raw} == {
            (phase, i) for phase in ("project", "cpp") for i in range(1, 21)
        }, "启动阶段采样不全"
        phases = defaultdict(lambda: defaultdict(list))
        for row in raw:
            marks = defaultdict(dict)
            for line in (args.trace / row["log"]).read_text(encoding="utf-8-sig").splitlines():
                match = re.match(r"(kestrel-startup|cpui): (.*?) at ([\d.]+) ms", line)
                if match:
                    domain, label, value = match.groups()
                    marks[domain].setdefault(label, float(value))
            pairs = {
                "profile+instance": ("kestrel-startup", "entry", "profile and instance ready"),
                "preferences+session": ("kestrel-startup", "workbench new", "preferences and session ready"),
                "window creation": ("cpui", "event loop running", "window created"),
                "renderer creation (includes fonts)": ("cpui", "window created", "renderer created"),
                "desktop+accessibility": ("cpui", "renderer created", "accessibility attached"),
                "first-frame layout+paint": ("cpui", "first frame started", "first frame drawn"),
                "post-paint to shown": ("cpui", "first frame drawn", "window shown"),
                "services": ("kestrel-startup", "services start", "services ready"),
                "workspace": ("kestrel-startup", "services ready", "workspace ready"),
                "editor disk": ("kestrel-startup", "editor load start", "editor disk read"),
                "editor HWND": ("kestrel-startup", "editor disk read", "editor control created"),
                "editor install": ("kestrel-startup", "editor control created", "editor text installed"),
            }
            for stage, (domain, start, end) in pairs.items():
                if row["phase"] == "project" and stage.startswith("editor "):
                    continue
                assert start in marks[domain] and end in marks[domain], (row["log"], stage)
                phases[row["phase"]][stage].append(marks[domain][end] - marks[domain][start])
        result["stages"] = {phase: {key: stats(values) for key, values in stages.items()} for phase, stages in phases.items()}
    args.output.write_text(json.dumps(result, ensure_ascii=False, indent=2), encoding="utf-8")
    print(json.dumps(result, ensure_ascii=False, indent=2))


if __name__ == "__main__":
    main()
