"""Shared trace normalization, capacity-table loading and selection."""
import argparse
import csv
from pathlib import Path
import sys


def normalize_trace(raw):
    trace = "".join(raw.strip().lower().split()).removeprefix("cluster")
    if trace in ("meta", "meta202401"):
        return "meta"
    if trace.isdigit():
        return trace
    raise ValueError(f"invalid trace: {raw}")


def load_table(path):
    with Path(path).open(newline="", encoding="utf-8-sig") as stream:
        reader = csv.DictReader(stream)
        if not {"cluster", "wss", "largemem", "smallmem"}.issubset(reader.fieldnames or ()):
            raise ValueError("table needs cluster,wss,largemem,smallmem columns")
        rows = {}
        for row in reader:
            if not row["cluster"].strip():
                continue
            trace = normalize_trace(row["cluster"])
            if trace in rows:
                raise ValueError(f"duplicate trace {trace} in {path}")
            rows[trace] = dict(row, cluster=trace)
    return rows


def select_traces(table, selection):
    if not selection:
        return list(table)
    tokens = [token for token in selection.split(",") if token.strip()]
    if not tokens:
        raise ValueError("trace selection is empty")
    traces = list(dict.fromkeys(normalize_trace(token) for token in tokens))
    missing = [trace for trace in traces if trace not in table]
    if missing:
        raise ValueError(f"traces missing from table: {','.join(missing)}")
    return traces


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--table", type=Path, required=True)
    parser.add_argument("--traces", required=True)
    args = parser.parse_args()
    try:
        table = load_table(args.table)
        traces = select_traces(table, args.traces)
    except (OSError, ValueError) as error:
        parser.error(str(error))
    writer = csv.DictWriter(sys.stdout, fieldnames=("cluster", "wss", "largemem", "smallmem"), lineterminator="\n")
    writer.writeheader()
    for trace in traces:
        writer.writerow({field: table[trace][field] for field in writer.fieldnames})


if __name__ == "__main__":
    main()
