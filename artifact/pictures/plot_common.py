"""Plot only explicitly selected run outputs; shared by the nine figure entry points."""
import argparse
import csv
import json
import math
import os
from pathlib import Path
import re
import statistics
import sys
from collections import defaultdict

sys.dont_write_bytecode = True
ARTIFACT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ARTIFACT / 'scripts'))
from trace_selection import normalize_trace

METHODS = ['mlog', 'segcache', 'LHD', 'slab']
VARIANTS = ['full', 'key_hash', 'simple_expiry', 'chain_hash']
LABELS = dict(mlog='LogCache', segcache='Segcache', LHD='LHD', slab='Slab',
              full='Full', key_hash='Key-hash', simple_expiry='Ordered-map', chain_hash='Chained-hash')
COLORS = dict(zip(METHODS, ['#ee4000', '#9acd32', '#a56cc1', '#5f9ea0']))
COLORS.update(dict(zip(VARIANTS, ['#ee4000', '#9acd32', '#ffa54f', '#a56cc1'])))
PROFILES = ['smallmem', 'largemem', 'wss']
SUFFIX = {'wss': 'wss', 'largemem': 'lm', 'smallmem': 'sm'}
KINDS = ['get', 'hash_get', 'set', 'hash_set']


def dependencies():
    global plt, np
    try:
        import matplotlib
        matplotlib.use('Agg')
        import matplotlib.pyplot as plt
        import numpy as np
    except ImportError as error:
        raise ValueError('Install plotting dependencies: artifact/.venv/bin/python -m pip install '
                         '-r artifact/pictures/requirements.txt') from error
    plt.rcParams.update({'font.family': 'DejaVu Sans', 'pdf.fonttype': 42,
                         'axes.spines.top': False, 'axes.spines.right': False})


def read_csv(path):
    with Path(path).open(newline='', encoding='utf-8-sig') as stream:
        return list(csv.DictReader(stream))


def number(row, column):
    try:
        value = float(row[column])
        if not math.isfinite(value):
            raise ValueError()
        return value
    except (KeyError, TypeError, ValueError) as error:
        raise ValueError(f'Missing/nonfinite {column}: {row.get("method", row.get("variant"))}/'
                         f'{row.get("trace")}/{row.get("mem_profile")}/run{row.get("run")}') from error


def selected_rows(path, traces=None, repeat=None):
    rows = read_csv(path)
    wanted = list(dict.fromkeys(normalize_trace(x) for x in traces.split(','))) if traces else None
    good = []
    seen = set()
    for original in rows:
        row = dict(original)
        row['trace'] = normalize_trace(str(row['trace']))
        if wanted is not None and row['trace'] not in wanted:
            continue
        if row.get('status') in ('skipped', 'dry_run'):
            continue
        if row.get('status') != 'ok':
            raise ValueError(f'Incomplete result in {path}: {row.get("status")} trace={row["trace"]}')
        if row.get('runner_rc', '0') not in ('', '0') or row.get('point_has_failures', '0') not in ('', '0'):
            raise ValueError(f'GC sweep contains failed cases: {path}')
        row['method'] = {'seg': 'segcache'}.get(row.get('method'), row.get('method'))
        if 'throughput_wo_miss_mqps' not in row:
            row['throughput_wo_miss_mqps'] = row.get('throughput_without_miss_mqps', '')
        if 'mlog_number' not in row:
            row['mlog_number'] = row.get('mlog_num', '')
        key = tuple(row.get(x, '') for x in ('variant', 'method', 'trace', 'mem_profile',
                                             'sweep', 'n_thread', 'mlog_number', 'k', 'run'))
        if key in seen:
            raise ValueError(f'Duplicate run in {path}: {key}')
        seen.add(key)
        good.append(row)
    if not good:
        raise ValueError(f'No successful selected runs in {path}')
    present = list(dict.fromkeys(r['trace'] for r in good))
    order = [t for t in wanted if t in present] if wanted is not None else present
    if repeat is not None:
        groups = defaultdict(set)
        for row in good:
            key = tuple(row.get(x, '') for x in ('variant', 'method', 'trace', 'mem_profile',
                                                 'sweep', 'n_thread', 'mlog_number', 'k'))
            groups[key].add(int(row['run']))
        for key, runs in groups.items():
            if runs != set(range(1, repeat + 1)):
                raise ValueError(f'Expected runs 1..{repeat}, found {sorted(runs)} for {key}')
    return good, order


def stats(values):
    return statistics.mean(values), statistics.stdev(values) if len(values) > 1 else 0.0


def width(traces, series=4):
    return max(4.5, min(22.0, 2.0 + len(traces) * max(0.85, series * 0.25)))


def label(trace):
    return 'Meta' if trace == 'meta' else f'cluster {trace}'


def decorate(ax, traces=None):
    ax.grid(axis='y', alpha=.22, linewidth=.6)
    ax.set_axisbelow(True)
    if traces is not None:
        ax.set_xticks(range(len(traces)), [label(t) for t in traces],
                      rotation=25 if len(traces) > 4 else 0,
                      ha='right' if len(traces) > 4 else 'center')
        ax.set_xlabel('Selected traces')


def legend(ax):
    handles, names = ax.get_legend_handles_labels()
    if handles:
        ax.legend(handles, names, loc='lower center', bbox_to_anchor=(.5, 1.02),
                  ncol=min(4, len(handles)), frameon=False, fontsize=9)


def save(fig, output, name, audit):
    output.mkdir(parents=True, exist_ok=True)
    target = output / f'{name}.pdf'
    fig.savefig(target, bbox_inches='tight', pad_inches=.08)
    audit.append({'file': target.name, 'width_inches': float(fig.get_figwidth()),
                  'height_inches': float(fig.get_figheight())})
    plt.close(fig)
    print(f'PDF: {target}')


def barplot(rows, traces, metric, ylabel, output, name, audit, series_key='method', baseline=None):
    order = VARIANTS if series_key == 'variant' else METHODS
    series = [s for s in order if any(r.get(series_key) == s for r in rows)]
    groups = defaultdict(list)
    for row in rows:
        if row.get(series_key) in series:
            groups[row['trace'], row[series_key]].append(number(row, metric))
    normalized = baseline is not None and baseline in series
    if baseline and not normalized:
        print(f'[plot] {name}: baseline {baseline} not selected; plotting absolute values')
    summaries = []
    fig, ax = plt.subplots(figsize=(width(traces, len(series)), 3.8), layout='constrained')
    bar_width = .8 / len(series)
    plotted = []
    for i, method in enumerate(series):
        means, errors = [], []
        for trace in traces:
            values = groups.get((trace, method), [])
            if not values:
                raise ValueError(f'Missing {metric} for {trace}/{method}')
            mean, std = stats(values)
            divisor = 1.0
            if normalized:
                base = groups.get((trace, baseline), [])
                if not base:
                    raise ValueError(f'Missing baseline {baseline} for {trace}')
                divisor = statistics.mean(base)
                if divisor <= 0:
                    print(f'[plot] {name}: undefined normalization for {trace}, baseline={divisor}')
            val = mean / divisor if divisor > 0 else float('nan')
            err = std / divisor if divisor > 0 else float('nan')
            means.append(val); errors.append(err)
            summaries.append({'trace': trace, 'series': method, 'metric': metric, 'n': len(values),
                              'mean': mean, 'std': std, 'plotted_mean': val, 'plotted_std': err})
        positions = np.arange(len(traces)) + (i - (len(series) - 1) / 2) * bar_width
        ax.bar(positions, means, bar_width, yerr=errors, capsize=3,
               label=LABELS[method], color=COLORS[method], edgecolor='black', linewidth=.65)
        plotted.extend(v + e for v, e in zip(means, errors) if math.isfinite(v + e))
    if normalized:
        ax.axhline(1, color='#b22222', linestyle='--', linewidth=1)
        unitless_label = re.sub(r'\s*\([^)]*\)', '', ylabel)
        ax.set_ylabel(f'Relative {unitless_label} ({LABELS[baseline]} = 1)')
    else:
        ax.set_ylabel(ylabel)
    ax.set_ylim(0, max(plotted + [1.0 if normalized else .01]) * 1.15)
    counts = sorted({item['n'] for item in summaries})
    fig.supxlabel('Mean ± SD; runs per point: ' + ', '.join(map(str, counts)), fontsize=8)
    decorate(ax, traces); legend(ax)
    save(fig, output, name, audit)
    audit[-1]['statistics'] = summaries
    audit[-1]['normalized_to'] = baseline if normalized else None


def partitions(rows, experiment):
    # Independent thread/log sweeps must not be averaged together as repetitions.
    keys = ['sweep', 'n_thread']
    if experiment != 7:
        keys.append('mlog_number')
    result = defaultdict(list)
    for row in rows:
        result[tuple(row.get(key, '') for key in keys)].append(row)
    many = len(result) > 1
    for i, (key, group) in enumerate(result.items(), 1):
        yield group, f'_sweep{i}' if many else '', dict(zip(keys, key))


def lines(rows, traces, experiment, output, suffix, audit):
    profiles = [p for p in PROFILES if any(r['mem_profile'] == p for r in rows)]
    if experiment == 6:
        panels = [(None, rows)]
    elif experiment == 7:
        panels = [(p, [r for r in rows if r['mem_profile'] == p]) for p in profiles]
    else:
        panels = [(None, rows)]
    for profile, subset in panels:
        metrics = [('throughput_mqps', 'Throughput (MQPS)')] if experiment != 8 else [
            ('gc_efficiency', 'GC efficiency'),
            ('live_bytes_moved_per_reclaimed_byte', 'Live bytes moved / reclaimed byte')]
        fig, axes = plt.subplots(1, len(metrics), squeeze=False,
                                  figsize=(max(5.3, 3.5 + len(traces) * .55) * len(metrics), 4.2),
                                  layout='constrained')
        summary = []
        for ax, (metric, ylabel) in zip(axes.flat, metrics):
            series = [(t, p) for t in traces for p in profiles] if experiment == 8 else [(t, profile) for t in traces]
            for i, (trace, mem) in enumerate(series):
                cases = [r for r in subset if r['trace'] == trace and (mem is None or r['mem_profile'] == mem)]
                points = profiles if experiment == 6 else sorted({int(number(r, 'k' if experiment == 8 else 'mlog_number')) for r in cases})
                groups = defaultdict(list)
                for row in cases:
                    x = row['mem_profile'] if experiment == 6 else int(number(row, 'k' if experiment == 8 else 'mlog_number'))
                    if experiment == 8 and (number(row, 'gc_runs') == 0 or number(row, 'gc_reclaimed_bytes') == 0):
                        continue  # Undefined efficiency, not an artificial 100% observation.
                    groups[x].append(number(row, metric))
                means, errors = [], []
                for x in points:
                    values = groups.get(x, [])
                    mean, std = stats(values) if values else (float('nan'), float('nan'))
                    means.append(mean); errors.append(std)
                    summary.append({'trace': trace, 'profile': mem, 'point': x, 'metric': metric,
                                    'n': len(values), 'mean': mean, 'std': std})
                xvals = list(range(len(points))) if experiment == 6 else points
                name = label(trace) + (f' / {mem}' if experiment == 8 else '')
                ax.errorbar(xvals, means, yerr=errors, capsize=3, marker=['o','s','D','^','v','P','X'][i % 7],
                            linewidth=1.8, label=name, linestyle='--' if experiment == 8 and mem == 'smallmem' else '-')
                if experiment == 6:
                    ax.set_xticks(xvals, [{'smallmem':'SC','largemem':'LC','wss':'WSS'}[p] for p in points])
                else:
                    ax.set_xticks(points)
            ax.set_xlabel({6:'Heap memory size', 7:'Number of logs', 8:'Candidate-log count ($k_b$)'}[experiment])
            ax.set_ylabel(ylabel); ax.set_ylim(bottom=0)
            decorate(ax); legend(ax)
        name = {6:'iops-mlog-memsens', 7:'iops-mlog_num', 8:'fig_k_sweep'}[experiment]
        if profile is not None:
            name += '_' + SUFFIX[profile]
        counts = sorted({item['n'] for item in summary})
        fig.supxlabel('Mean ± SD; valid runs per point: ' + ', '.join(map(str, counts)), fontsize=8)
        save(fig, output, name + suffix, audit)
        audit[-1]['statistics'] = summary


def latency_groups(summary, manifest, directory, traces, repeat):
    rows, order = selected_rows(summary, traces, repeat)
    identity = lambda r: tuple(r.get(k, '') for k in ('method','trace','mem_profile','sweep','run','n_thread','mlog_number'))
    expected = {identity(r) for r in rows}
    found = set()
    groups = defaultdict(list)
    for entry in read_csv(manifest):
        entry['trace'] = normalize_trace(entry['trace'])
        key = identity(entry)
        if key not in expected or entry['status'] != 'ok':
            continue
        path = directory / Path(entry['file']).name
        with path.open(newline='') as stream:
            for sample in csv.DictReader(stream):
                if sample['kind'] in KINDS:
                    groups[entry['trace'], entry['method'], sample['kind']].append(number(sample, 'latency_ns'))
        found.add(key)
    if expected - found:
        raise ValueError(f'Missing latency CSVs for {len(expected - found)} runs; inspect {manifest}')
    return groups, order, rows


def boxes(groups, traces, output, audit):
    methods = [m for m in METHODS if any(k[1] == m for k in groups)]
    if not methods:
        raise ValueError('No operation latency samples')
    for kind in KINDS:
        fig, ax = plt.subplots(figsize=(width(traces, len(methods)), 4.0), layout='constrained')
        summary = []
        for i, method in enumerate(methods):
            data, positions = [], []
            for j, trace in enumerate(traces):
                values = groups.get((trace, method, kind), [])
                if not values:
                    continue
                data.append(values)
                positions.append(j + (i - (len(methods)-1)/2) * .8/len(methods))
                summary.append({'trace':trace, 'series':method, 'samples':len(values),
                                'p50_ns':float(np.percentile(values,50)), 'p99_ns':float(np.percentile(values,99))})
            if data:
                bp = ax.boxplot(data, positions=positions, widths=.7/len(methods),
                                whis=(0,99), showfliers=False, patch_artist=True, manage_ticks=False)
                for patch in bp['boxes']:
                    patch.set_facecolor(COLORS[method])
                ax.plot([], [], color=COLORS[method], linewidth=6, label=LABELS[method])
        if not summary:
            plt.close(fig)
            print(f'[plot] No samples for {kind}; skipped')
            continue
        ax.set_yscale('symlog', linthresh=1)
        ax.set_ylabel(f'{kind.upper()} latency (ns)')
        decorate(ax, traces); legend(ax)
        save(fig, output, f'fig_box_{kind}', audit)
        audit[-1]['statistics'] = summary


def safe_json(value):
    if isinstance(value, float) and not math.isfinite(value):
        return None
    if isinstance(value, dict):
        return {k:safe_json(v) for k,v in value.items()}
    if isinstance(value, list):
        return [safe_json(v) for v in value]
    return value


def main(experiment=None, argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--experiment', type=int, choices=range(1,10), default=experiment)
    parser.add_argument('--input', type=Path)
    parser.add_argument('--out-dir', type=Path)
    parser.add_argument('--traces')
    parser.add_argument('--repeat', type=int)
    parser.add_argument('--latency-dir', type=Path)
    parser.add_argument('--manifest', type=Path)
    parser.add_argument('--check-deps', action='store_true')
    args = parser.parse_args(argv)
    try:
        dependencies()
        if args.check_deps:
            return 0
        if args.experiment is None:
            parser.error('--experiment is required')
        if args.repeat is not None and args.repeat < 1:
            parser.error('--repeat must be positive')
        exp = args.experiment
        default = ARTIFACT / f'results/exp{exp}' / ('summary_k_sweep.csv' if exp == 8 else 'summary.csv')
        source = args.input or Path(os.environ.get('INPUT_CSV', default))
        output = args.out_dir or source.parent / 'charts'
        previous = {}
        previous_path = output / 'plot_manifest.json'
        if previous_path.exists():
            previous = json.loads(previous_path.read_text())
        audit = []
        if exp == 4:
            groups, traces, rows = latency_groups(source, args.manifest or source.parent/'latency_manifest.csv',
                args.latency_dir or source.parent/'latency_csv', args.traces, args.repeat)
            boxes(groups, traces, output, audit)
        else:
            rows, traces = selected_rows(source, args.traces, args.repeat)
            for partition, suffix, config in partitions(rows, exp):
                if exp in (6,7,8):
                    lines(partition, traces, exp, output, suffix, audit)
                    continue
                for profile in PROFILES:
                    group = [r for r in partition if r['mem_profile'] == profile]
                    if not group:
                        continue
                    present = [t for t in traces if any(r['trace'] == t for r in group)]
                    tail = '-' + SUFFIX[profile] + suffix
                    if exp == 1:
                        specs = [('throughput_wo_miss_mqps','Throughput (MQPS)','iops',None)]
                    elif exp == 2:
                        for row in group:
                            if number(row,'overall_lat_samples') <= 0:
                                raise ValueError('Latency sample count must be positive')
                        specs = [('overall_p50_ns','P50 latency (ns)','latency-p50','slab'),
                                 ('overall_p95_ns','P95 latency (ns)','latency-p95','slab')]
                    elif exp == 3:
                        specs = [('miss_ratio','miss ratio','missratio','slab')]
                    elif exp == 5:
                        specs = [('throughput_mqps','throughput','iops','full'),
                                 ('avg_latency_ns','mean latency (ns)','latency','full'),
                                 ('miss_ratio','miss ratio','missratio','full')]
                    else:
                        specs = [('anon_rss_time_avg_bytes','anonymous RSS (bytes)','anonrss-avg','mlog'),
                                 ('anon_rss_sampled_max_bytes','peak anonymous RSS (bytes)','anonrss-max','mlog')]
                    for metric,ylabel,name,baseline in specs:
                        barplot(group,present,metric,ylabel,output,name+tail,audit,
                                'variant' if exp==5 else 'method',baseline)
                        audit[-1]['configuration'] = config
        if not audit:
            raise ValueError('No figures generated')
        output.mkdir(parents=True,exist_ok=True)
        report = {'generator':'artifact_plot_common_v1', 'experiment':exp, 'source':str(source.resolve()), 'traces':traces,
                  'repeat_requested':args.repeat, 'rows':len(rows),
                  'error_bars':'sample standard deviation across runs; normalized by baseline mean',
                  'figures':audit}
        if previous.get('generator') == 'artifact_plot_common_v1':
            fresh = {item['file'] for item in audit}
            for item in previous.get('figures', []):
                name = item.get('file', '')
                if name and name == Path(name).name and name.endswith('.pdf') and name not in fresh:
                    (output/name).unlink(missing_ok=True)
        (output/'plot_manifest.json').write_text(json.dumps(safe_json(report),ensure_ascii=False,indent=2)+'\n')
        return 0
    except (OSError, ValueError, KeyError) as error:
        print(f'[plot] ERROR: {error}',file=sys.stderr)
        return 1


if __name__ == '__main__':
    sys.exit(main())
