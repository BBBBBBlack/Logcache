#!/usr/bin/env python3
"""Sample replay anonymous RSS. This is NOT exact metadata size.

Exact metadata accounting needs per-engine allocation counters; subtracting a
configured heap size from RSS is invalid because cache pages can be nonresident.
Anonymous RSS excludes file-backed trace mmap pages but includes cache contents.
"""

import argparse
import csv
import os
from pathlib import Path
import re
import signal
import subprocess
import sys
sys.dont_write_bytecode = True
from trace_selection import load_table, normalize_trace, select_traces
import tempfile
import time


ROOT = Path(__file__).resolve().parents[2]
METHODS = {
    "mlog": ("mlog", "mlog_heap_mem"),
    "segcache": ("seg", "heap_mem"),
    "slab": ("slab", "slab_mem"),
    "LHD": ("LHD", "heap_mem"),
}
PROFILES = ("wss", "largemem", "smallmem")
OPTION_LINE = re.compile(r"^\s*#?\s*([A-Za-z_][A-Za-z_0-9]*):\s*(.*?)\s*$")
SUMMARY_FIELDS = (
    "method", "trace", "mem_profile", "run", "heap_mem_bytes", "binary_path", "status",
    "runtime_s", "sample_count", "anon_rss_time_avg_bytes",
    "anon_rss_sampled_max_bytes", "total_rss_max_bytes", "log_file",
)


def csv_selection(raw, allowed=None):
    values = [value.strip() for value in raw.split(",") if value.strip()]
    if not values or (allowed is not None and any(v not in allowed for v in values)):
        raise ValueError(f"invalid selection: {raw}")
    return list(dict.fromkeys(values))


def trace_from_path(path):
    name = Path(path).name
    return normalize_trace(name.removesuffix(".bin"))


def find_trace_conf(lines, trace):
    path = None
    for line in lines:
        match = OPTION_LINE.match(line)
        if not match:
            continue
        key, value = match.groups()
        if key == "trace_path":
            path = value
        elif key == "default_ttl_list" and path is not None:
            if trace_from_path(path) == trace:
                return path, value
            path = None
    raise ValueError(f"trace {trace} is missing from method config")


def make_config(lines, method, trace, heap_bytes, trace_dir, max_trace_time,
                supports_max_trace_time):
    source_path, ttl = find_trace_conf(lines, trace)
    trace_path = (trace_dir / Path(source_path).name).resolve()
    if not trace_path.is_file():
        raise FileNotFoundError(trace_path)
    mem_key = METHODS[method][1]
    excluded = {"trace_path", "default_ttl_list", "heap_mem", "mlog_heap_mem",
                "slab_mem", "max_trace_time_sec"}
    kept = [line for line in lines if not (
        (match := OPTION_LINE.match(line)) and match.group(1) in excluded
    )]
    if kept and not kept[-1].endswith("\n"):
        kept[-1] += "\n"
    kept.extend((f"trace_path: {trace_path}\n", f"default_ttl_list: {ttl}\n",
                 f"{mem_key}: {heap_bytes}\n"))
    if supports_max_trace_time:
        kept.append(f"max_trace_time_sec: {max_trace_time}\n")
    return "".join(kept)


def current_anon_rss_kib(pid):
    try:
        with open(f"/proc/{pid}/status", encoding="ascii") as stream:
            for line in stream:
                if line.startswith("RssAnon:"):
                    return int(line.split()[1])
    except (FileNotFoundError, ProcessLookupError):
        return None
    return None


def sample_process(command, conf, log_file, interval):
    start = time.monotonic()
    with log_file.open("w") as log:
        proc = subprocess.Popen([str(command), str(conf)], cwd=log_file.parent,
                                stdout=log, stderr=subprocess.STDOUT,
                                start_new_session=True)
        prev_time = start
        prev_anon = None
        weighted_anon = 0.0
        covered_seconds = 0.0
        samples = 0
        max_anon = 0
        try:
            while True:
                now = time.monotonic()
                anon = current_anon_rss_kib(proc.pid)
                if anon is not None:
                    if prev_anon is not None:
                        duration = now - prev_time
                        weighted_anon += prev_anon * duration
                        covered_seconds += duration
                    prev_anon = anon
                    prev_time = now
                    samples += 1
                    max_anon = max(max_anon, anon)
                pid, status, usage = os.wait4(proc.pid, os.WNOHANG)
                if pid:
                    proc.returncode = os.waitstatus_to_exitcode(status)
                    break
                time.sleep(interval)
        except BaseException:
            try:
                os.killpg(proc.pid, signal.SIGTERM)
                os.waitpid(proc.pid, 0)
            except ProcessLookupError:
                pass
            raise
    runtime = time.monotonic() - start
    avg_bytes = round(weighted_anon / covered_seconds * 1024) if covered_seconds else ""
    return proc.returncode, runtime, samples, avg_bytes, max_anon * 1024, usage.ru_maxrss * 1024


def write_aggregate(rows, out_dir):
    groups = {}
    for row in rows:
        if row["status"] != "ok" or not row["anon_rss_time_avg_bytes"]:
            continue
        groups.setdefault((row["method"], row["mem_profile"]), []).append(row)
    with (out_dir / "aggregate.csv").open("w", newline="") as stream:
        writer = csv.writer(stream)
        writer.writerow(("method", "mem_profile", "successful_runs",
                         "mean_time_avg_anon_rss_bytes", "max_sampled_anon_rss_bytes"))
        for (method, profile), cases in sorted(groups.items()):
            writer.writerow((method, profile, len(cases),
                             round(sum(int(x["anon_rss_time_avg_bytes"]) for x in cases) / len(cases)),
                             max(int(x["anon_rss_sampled_max_bytes"]) for x in cases)))


def load_reused_rows(path, method, traces, profiles, repeat, table, binary):
    with path.open(newline="") as stream:
        reader = csv.DictReader(stream)
        if not set(SUMMARY_FIELDS).difference({"binary_path"}).issubset(reader.fieldnames or ()):
            raise ValueError(f"reuse summary has incompatible columns: {path}")
        rows = [row for row in reader if row["method"] == method]
    expected = {(trace, profile, run)
                for trace in traces for profile in profiles
                for run in range(1, repeat + 1)}
    actual = {(row["trace"], row["mem_profile"], int(row["run"])) for row in rows}
    if len(rows) != len(expected) or actual != expected:
        raise ValueError(f"reuse summary does not contain every {method} case exactly once")
    for row in rows:
        if row["status"] != "ok":
            raise ValueError(f"cannot reuse incomplete {method} case")
        if int(row["heap_mem_bytes"]) != int(table[row["trace"]][row["mem_profile"]]):
            raise ValueError(f"heap size mismatch for reused {method}/{row['trace']}")
        log_path = Path(row["log_file"])
        if not log_path.is_absolute():
            log_path = ROOT / log_path
        if not log_path.is_file():
            raise FileNotFoundError(log_path)
        row["binary_path"] = str(binary.resolve())
    return rows


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--table", type=Path, default=ROOT / "scripts/missratiomem.csv")
    parser.add_argument("--build-dir", type=Path, default=ROOT / "build_o3/benchmarks")
    parser.add_argument("--non-mlog-build-dir", type=Path,
                        help="Use these executables/configs for segcache, slab and LHD")
    parser.add_argument("--reuse-mlog-summary", type=Path,
                        help="Reuse completed mlog cases from an earlier summary.csv")
    parser.add_argument("--out-dir", type=Path, default=ROOT / "artifact/results/exp9")
    parser.add_argument("--trace-dir", type=Path, default=Path("/mnt/data/segbin"))
    parser.add_argument("--methods", default="mlog,segcache,slab,LHD")
    parser.add_argument("--traces", "--trace", default="3,7,26,34,45,50,meta")
    parser.add_argument("--mem-profiles", default="wss")
    parser.add_argument("--repeat", type=int, default=1)
    parser.add_argument("--interval", type=float, default=0.2)
    parser.add_argument("--max-trace-time-sec", type=int, default=0)
    parser.add_argument("--dry-run", action="store_true")
    parser.add_argument("--plot", action="store_true", help="Generate PDFs after successful collection")
    args = parser.parse_args()
    if args.repeat < 1 or args.interval <= 0 or args.max_trace_time_sec < 0:
        parser.error("repeat and interval must be positive; max-trace-time-sec nonnegative")
    if args.non_mlog_build_dir and args.max_trace_time_sec != 0:
        parser.error("non-mlog origin replay does not support max-trace-time-sec")
    try:
        methods = csv_selection(args.methods, METHODS)
        profiles = csv_selection(args.mem_profiles, PROFILES)
        table = load_table(args.table)
        traces = select_traces(table, args.traces)
    except (OSError, ValueError) as error:
        parser.error(str(error))

    plot_helper = ROOT / "artifact/scripts/plot_results.sh"
    if args.plot and not args.dry_run:
        subprocess.run(["bash", str(plot_helper), "--check"], check=True)

    print("Metric: anonymous RSS (excludes trace mmap, includes cache data); NOT exact metadata.", flush=True)
    args.out_dir = args.out_dir.resolve()
    args.out_dir.mkdir(parents=True, exist_ok=True)
    rows = []
    summary = args.out_dir / "summary.csv"
    with summary.open("w", newline="") as stream:
        writer = csv.DictWriter(stream, fieldnames=SUMMARY_FIELDS)
        writer.writeheader()
        if args.reuse_mlog_summary:
            if "mlog" in methods:
                parser.error("omit mlog from --methods when reusing mlog results")
            mlog_binary = args.build_dir / "trace_replay_mlog"
            try:
                reused = load_reused_rows(args.reuse_mlog_summary, "mlog", traces,
                                          profiles, args.repeat, table, mlog_binary)
            except (OSError, ValueError) as error:
                parser.error(str(error))
            for row in reused:
                writer.writerow(row)
            rows.extend(reused)
            stream.flush()
            write_aggregate(rows, args.out_dir)
        for method in methods:
            suffix, _ = METHODS[method]
            build_dir = (args.non_mlog_build_dir if method != "mlog" and
                         args.non_mlog_build_dir else args.build_dir)
            binary = build_dir / f"trace_replay_{suffix}"
            conf = build_dir / f"trace_replay_{suffix}.conf"
            if not binary.is_file() or not conf.is_file():
                parser.error(f"missing binary or config: {binary}, {conf}")
            lines = conf.read_text().splitlines(keepends=True)
            (args.out_dir / method).mkdir(exist_ok=True)
            for trace in traces:
                for profile in profiles:
                    heap_bytes = int(table[trace][profile])
                    config_text = make_config(lines, method, trace, heap_bytes,
                                              args.trace_dir, args.max_trace_time_sec,
                                              method == "mlog" or not args.non_mlog_build_dir)
                    for run in range(1, args.repeat + 1):
                        log_file = args.out_dir / method / f"trace_{trace}_{profile}_run{run}.log"
                        print(f"[{method} trace={trace} {profile} run={run}]", flush=True)
                        row = dict(method=method, trace=trace, mem_profile=profile, run=run,
                                   heap_mem_bytes=heap_bytes, binary_path=str(binary.resolve()),
                                   status="dry_run" if args.dry_run else "",
                                   runtime_s="", sample_count="", anon_rss_time_avg_bytes="",
                                   anon_rss_sampled_max_bytes="", total_rss_max_bytes="",
                                   log_file=str(log_file))
                        if not args.dry_run:
                            with tempfile.NamedTemporaryFile(mode="w", suffix=".conf", delete=False) as temp:
                                temp.write(config_text)
                                temp_path = Path(temp.name)
                            try:
                                rc, runtime, samples, avg, peak_anon, peak_total = sample_process(
                                    binary.resolve(), temp_path, log_file, args.interval)
                                row.update(status="ok" if rc == 0 else f"failed({rc})",
                                           runtime_s=f"{runtime:.3f}", sample_count=samples,
                                           anon_rss_time_avg_bytes=avg,
                                           anon_rss_sampled_max_bytes=peak_anon,
                                           total_rss_max_bytes=peak_total)
                            finally:
                                temp_path.unlink(missing_ok=True)
                        writer.writerow(row)
                        stream.flush()
                        rows.append(row)
                        write_aggregate(rows, args.out_dir)
    print(f"summary: {summary}")
    failed = any(row["status"].startswith("failed") for row in rows)
    if args.plot and not args.dry_run and not failed:
        subprocess.run(["bash", str(plot_helper), "9", str(args.out_dir),
                        ",".join(traces), str(args.repeat)], check=True)
    return int(failed)


if __name__ == "__main__":
    sys.exit(main())
