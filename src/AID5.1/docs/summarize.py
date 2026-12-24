import argparse
import csv
import math
from collections import defaultdict
from pathlib import Path


def read_csv(path):
    with path.open(newline="", encoding="utf-8-sig") as file:
        return list(csv.DictReader(file))


def write_csv(path, rows):
    with path.open("w", newline="", encoding="utf-8") as file:
        writer = csv.DictWriter(file, fieldnames=rows[0].keys())
        writer.writeheader()
        writer.writerows(rows)


def percentile(sorted_values, fraction):
    position = (len(sorted_values) - 1) * fraction
    lower = math.floor(position)
    upper = math.ceil(position)
    return sorted_values[lower] + (sorted_values[upper] - sorted_values[lower]) * (position - lower)


def describe(values):
    values = sorted(values)
    return {
        "samples": len(values),
        "median_ms": round(percentile(values, 0.50), 6),
        "p95_ms": round(percentile(values, 0.95), 6),
        "p99_ms": round(percentile(values, 0.99), 6),
        "max_ms": round(values[-1], 6),
    }


def ready(row):
    return row["ready_resources"] == "18" and row["pending_resources"] == "0" and row["failed_resources"] == "0"


def lab1(directory):
    metadata = []
    datasets = {}
    for mode in ("baseline", "streaming-only", "jobs"):
        for trial in range(1, 7):
            path = directory / f"{mode}-{trial}.csv"
            rows = read_csv(path)
            if len(rows) != 2400 or float(rows[0]["elapsed_ms"]) < 2000:
                raise ValueError(f"{path} requires 2400 frames and at least 2 seconds of warm-up")
            load = int(rows[0]["load_frame"])
            first = int(rows[0]["frame"])
            if not all(row["mode"] == mode and int(row["frame"]) == first + i for i, row in enumerate(rows)):
                raise ValueError(f"{path} contains wrong modes or missing frames")
            load_rows = [row for row in rows if load <= int(row["frame"]) < load + 64]
            steady_rows = rows[-600:]
            if len(load_rows) != 64 or not all(map(ready, steady_rows)):
                raise ValueError(f"{path} lacks the load window or 600 frames after all 18 assets are ready")
            complete = next(row for row in rows if ready(row))
            batch_ms = float(complete["elapsed_ms"]) + float(complete["frame_ms"]) - float(load_rows[0]["elapsed_ms"])

            windows = {
                "all": (rows, ("frame_ms",)),
                "load64": (load_rows, ("frame_ms", "resource_pump_ms")),
                "steady600": (steady_rows, ("frame_ms", "render_prepare_ms", "snapshot_ms", "render_submit_ms")),
            }
            for window, (window_rows, metrics) in windows.items():
                for metric in metrics:
                    datasets[mode, window, metric, trial] = [float(row[metric]) for row in window_rows]
            datasets[mode, "batch", "ready_ms", trial] = [batch_ms]
            metadata.append({
                "mode": mode, "run": trial, "warmup_ms": rows[0]["elapsed_ms"],
                "first_load_frame": load, "first_ready_frame": complete["frame"],
                "batch_ready_ms": round(batch_ms, 6),
                "load_frames_over_16_67_ms": sum(float(row["frame_ms"]) > 1000 / 60 for row in load_rows),
            })
    write_csv(directory / "run-details.csv", metadata)
    return datasets


def summarize(directory, datasets):
    per_run = []
    grouped = defaultdict(list)
    for (mode, window, metric, trial), values in datasets.items():
        per_run.append({"mode": mode, "window": window, "metric": metric, "run": trial, **describe(values)})
        grouped[mode, window, metric].append(values)

    summary = []
    for (mode, window, metric), runs in grouped.items():
        p99s = [percentile(sorted(values), 0.99) for values in runs]
        summary.append({
            "mode": mode, "window": window, "metric": metric, "runs": len(runs),
            **describe([value for values in runs for value in values]),
            "run_p99_min_ms": round(min(p99s), 6), "run_p99_max_ms": round(max(p99s), 6),
        })
    write_csv(directory / "per-run.csv", per_run)
    write_csv(directory / "summary.csv", summary)


def main():
    parser = argparse.ArgumentParser(description="Summarize six repetitions of the Lab 1 benchmark")
    parser.add_argument("directory", type=Path)
    args = parser.parse_args()
    summarize(args.directory, lab1(args.directory))


if __name__ == "__main__":
    main()
