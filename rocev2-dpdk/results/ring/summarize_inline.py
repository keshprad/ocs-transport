"""Compare four-Spark TX inlining trials with archived driver-default runs."""

import argparse
import json
from pathlib import Path
from statistics import median
from tarfile import open as open_tar


RING_RESULTS = Path(__file__).resolve().parent
BASELINE = RING_RESULTS / "2026-12-01/four-spark-verbs-inline/default-trials.tar.gz"
SLIDE_BASELINE = RING_RESULTS / "2026-11-29/full-duplex-four-spark-verbs-sg"
HOSTS = ("spark-01", "spark-02", "spark-03", "spark-04")


def summarize_rates(rates):
    if len(rates) != 3 or not all(0 < rate <= 800 for rate in rates):
        raise ValueError("expected three valid four-Spark trial rates")
    ring_rate = median(rates)
    return {
        "trial_ring_gbps": rates,
        "median_ring_gbps": ring_rate,
        "median_per_spark_gbps": ring_rate / len(HOSTS),
    }


def baseline_rates():
    with open_tar(BASELINE) as archive:
        report = json.load(archive.extractfile("default/results.json"))
        return [
            json.load(archive.extractfile(f"default/{trial['attempt']}-shared.json"))["ring_gbps"]
            for trial in report["trials"]
        ]


def slide_baseline_rates():
    report = json.loads((SLIDE_BASELINE / "results.json").read_text())
    with open_tar(SLIDE_BASELINE / "endpoints.tar.gz") as archive:
        return [
            json.load(archive.extractfile(f"./{trial['attempt']}-shared.json"))["ring_gbps"]
            for trial in report["trials"]
        ]


def read_trials(trials):
    report = json.loads((trials / "results.json").read_text())
    mode = report["mode"]
    if mode.endswith(", txqs_min_inline=0 on all endpoints"):
        profile = "inline"
    elif mode.endswith(", driver-default TX inlining with benchmark diagnostics"):
        profile = "driver-default"
    else:
        raise ValueError("expected trials from the four-Spark inline benchmark runner")
    rates = []
    confirmed = {"tx": 0, "rx": 0}
    for trial in report["trials"]:
        attempt = trial["attempt"]
        for host in HOSTS:
            for direction in ("forward", "reverse"):
                for role in confirmed:
                    log = trials / f"{attempt}-{host}-{direction}-{role}.txt"
                    confirmed[role] += "INLIN (inline data)" in log.read_text()
        rates.append(json.loads((trials / f"{attempt}-shared.json").read_text())["ring_gbps"])
    return profile, rates, confirmed


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("trials", type=Path, help="completed four-Spark ring trials")
    args = parser.parse_args()
    baseline = summarize_rates(baseline_rates())
    profile, rates, confirmed = read_trials(args.trials)
    measured = summarize_rates(rates)
    workers_per_role = 2 * len(HOSTS) * len(rates)
    delta = 100 * (measured["median_ring_gbps"] / baseline["median_ring_gbps"] - 1)
    comparison = {
        "metric": "payload goodput from receiver-port counters while all eight senders are active",
        "driver_default_archive": BASELINE.name,
        "driver_default": baseline,
        "inline_tx_log_evidence": {
            "senders_confirmed": confirmed["tx"],
            "receivers_confirmed": confirmed["rx"],
            "logs_per_role": workers_per_role,
        },
        "change_percent_vs_driver_default": delta,
    }
    output = args.trials / f"{profile}-comparison.json"
    print(f"mlx5 inline TX log evidence: {confirmed['tx']}/{workers_per_role} sender logs, "
          f"{confirmed['rx']}/{workers_per_role} receiver logs.")
    if profile == "inline":
        comparison.update(txqs_min_inline=0, inline=measured)
        label = "txqs_min_inline=0"
    else:
        slide_baseline = summarize_rates(slide_baseline_rates())
        slide_delta = 100 * (measured["median_ring_gbps"] / slide_baseline["median_ring_gbps"] - 1)
        comparison.update(
            txqs_min_inline=None,
            driver_default_rerun=measured,
            slide_driver_default=slide_baseline,
            change_percent_vs_slide_driver_default=slide_delta,
        )
        label = "Driver-default rerun"
    output.write_text(json.dumps(comparison, indent=2) + "\n")
    print(f"{label}: {measured['median_per_spark_gbps']:.2f} Gb/s per Spark "
          f"({measured['median_ring_gbps']:.2f} Gb/s ring aggregate)")
    print(f"December 1 driver default: {baseline['median_per_spark_gbps']:.2f} Gb/s per Spark "
          f"({baseline['median_ring_gbps']:.2f} Gb/s ring aggregate), change {delta:+.2f}%")
    if profile == "driver-default":
        print(f"Slide 128 driver default: {slide_baseline['median_per_spark_gbps']:.2f} Gb/s per Spark "
              f"({slide_baseline['median_ring_gbps']:.2f} Gb/s ring aggregate), change {slide_delta:+.2f}%")
    print(f"Comparison report: {output}")


if __name__ == "__main__":
    main()
