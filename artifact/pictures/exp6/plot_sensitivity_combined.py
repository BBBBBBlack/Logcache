#!/usr/bin/env python3
"""Optional Figure 12 composition using explicitly supplied Exp6 and Exp7 results."""
import argparse
from collections import defaultdict
from pathlib import Path
import sys
sys.dont_write_bytecode = True
sys.path.insert(0,str(Path(__file__).resolve().parents[1]))
import plot_common as plot


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--mem-input',type=Path,default=plot.ARTIFACT/'results/exp6/summary.csv')
    parser.add_argument('--log-input',type=Path,default=plot.ARTIFACT/'results/exp7/summary.csv')
    parser.add_argument('--out-dir',type=Path)
    parser.add_argument('--traces')
    parser.add_argument('--repeat',type=int)
    args=parser.parse_args()
    plot.dependencies()
    mem, mt=plot.selected_rows(args.mem_input,args.traces,args.repeat)
    logs, lt=plot.selected_rows(args.log_input,args.traces,args.repeat)
    traces=[t for t in mt if t in lt]
    if not traces:
        raise ValueError('No common traces between Exp6 and Exp7')
    if len(list(plot.partitions(mem,6)))!=1 or len(list(plot.partitions(logs,7)))!=1:
        raise ValueError('Select one sweep configuration for the combined figure')
    if len({r['mem_profile'] for r in logs})!=1:
        raise ValueError('Log-count panel requires one memory profile')
    fig,axes=plot.plt.subplots(1,2,figsize=(max(10,7+len(traces)),4.3),layout='constrained')
    for ax,rows,kind in zip(axes,[mem,logs],[6,7]):
        points=([p for p in plot.PROFILES if any(r['mem_profile']==p for r in rows)] if kind==6
                else sorted({int(plot.number(r,'mlog_number')) for r in rows}))
        for trace in traces:
            groups=defaultdict(list)
            for row in rows:
                if row['trace']==trace and row['method']=='mlog':
                    key=row['mem_profile'] if kind==6 else int(plot.number(row,'mlog_number'))
                    groups[key].append(plot.number(row,'throughput_mqps'))
            values=[plot.stats(groups[p]) if groups[p] else (float('nan'),float('nan')) for p in points]
            ax.errorbar(range(len(points)) if kind==6 else points,[v[0] for v in values],
                        yerr=[v[1] for v in values],capsize=3,marker='o',label=plot.label(trace))
        ax.set_xticks(range(len(points)) if kind==6 else points,
                      [dict(smallmem='SC',largemem='LC',wss='WSS')[p] for p in points] if kind==6 else points)
        ax.set_xlabel('Heap memory size' if kind==6 else 'Number of logs')
        ax.set_ylabel('Throughput (MQPS)');ax.set_ylim(bottom=0)
        plot.decorate(ax);plot.legend(ax)
    plot.save(fig,args.out_dir or args.mem_input.parent/'charts','fig_sensitivity_combined',[])


if __name__=='__main__':
    main()
