#!/usr/bin/env python3
"""Optional export of operation samples with manifest-backed run/profile labels.

The automatic Exp4 plotter reads raw samples directly; this export is not required.
"""
import argparse
import csv
from pathlib import Path
import sys
sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from plot_common import ARTIFACT, read_csv, selected_rows


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--input', type=Path, default=ARTIFACT/'results/exp4/summary.csv')
    parser.add_argument('--manifest', type=Path)
    parser.add_argument('--latency-dir', type=Path)
    parser.add_argument('--output', type=Path)
    parser.add_argument('--traces')
    parser.add_argument('--repeat', type=int)
    args = parser.parse_args()
    rows, _ = selected_rows(args.input, args.traces, args.repeat)
    columns = ['method','trace','mem_profile','sweep','run','n_thread','mlog_number']
    expected = {tuple(r.get(k,'') for k in columns) for r in rows}
    manifest = args.manifest or args.input.parent/'latency_manifest.csv'
    directory = args.latency_dir or args.input.parent/'latency_csv'
    output = args.output or args.input.parent/'latency_box_data.csv'
    output.parent.mkdir(parents=True,exist_ok=True)
    found = set()
    with output.open('w',newline='') as stream:
        writer = csv.DictWriter(stream,fieldnames=columns+['sample_idx','kind','latency_ns'])
        writer.writeheader()
        for entry in read_csv(manifest):
            key = tuple(entry.get(k,'') for k in columns)
            if entry['status']!='ok' or key not in expected:
                continue
            with (directory/Path(entry['file']).name).open(newline='') as samples:
                for sample in csv.DictReader(samples):
                    writer.writerow({**{k:entry.get(k,'') for k in columns},**sample})
            found.add(key)
    if expected-found:
        raise ValueError(f'Missing sample files for {len(expected-found)} runs')
    print(output)


if __name__=='__main__':
    main()
