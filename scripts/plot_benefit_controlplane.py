#!/usr/bin/env python3
# scripts/plot_benefit_controlplane.py - load-sweep version
# X-axis: arrival_rate_k (k req/s), Y-axis: goodput_pct / goodput_rps / utilization

import sys, os, glob
from datetime import date
import pandas as pd
import matplotlib
matplotlib.use('Agg')
import matplotlib.pyplot as plt

SCHED_ORDER = ['CocoServe-G1', 'CocoServe-GInf', 'CocoServe']
SCHED_STYLE = {
    'CocoServe-G1':   {'label':'CocoServe-G1 (G=1)',             'color':'#d62728','marker':'v','linestyle':'--','linewidth':2.0,'markersize':7},
    'CocoServe':      {'label':'CocoServe (G=auto, Dist. ILP)',  'color':'#1f77b4','marker':'s','linestyle':'-', 'linewidth':2.2,'markersize':7},
    'CocoServe-GInf': {'label':'CocoServe-GInf (G=inf)',         'color':'#8c5e1a','marker':'D','linestyle':':', 'linewidth':2.0,'markersize':6},
}
OUTPUT_DIR = 'outputs/benefit_controlplane/plot'

def _load_csv(paths):
    frames = []
    for p in paths:
        if not os.path.isfile(p): print('[WARN] skip', p, file=sys.stderr); continue
        frames.append(pd.read_csv(p))
    if not frames: raise SystemExit('[ERROR] No valid input files found.')
    df = pd.concat(frames, ignore_index=True)
    for col in ['arrival_rate_k','goodput_rps','goodput_pct','avg_utilization_pct','success_count','total_tasks']:
        if col in df.columns: df[col] = pd.to_numeric(df[col], errors='coerce')
    if 'arrival_rate_k' not in df.columns:
        raise SystemExit('[ERROR] CSV missing arrival_rate_k column. Use load-sweep CSV.')
    return df

def _auto_discover():
    cands = sorted(glob.glob('outputs/benefit_controlplane/benefit_controlplane_*.csv'), key=os.path.getmtime, reverse=True)
    for c in cands:
        try:
            if open(c).readline().split(',')[0].strip() == 'arrival_rate_k':
                print('[plot] Auto-detected:', c); return c
        except: continue
    raise SystemExit('[ERROR] No arrival_rate_k CSV found. Run run_benefit_controlplane.sh.')

def plot_metric(df, x_col, y_col, ylabel, title, out_path):
    fig, ax = plt.subplots(figsize=(7, 4.5))
    present = set(df['scheduler'].dropna().unique())
    for sched in SCHED_ORDER:
        if sched not in present: continue
        st = SCHED_STYLE[sched]
        sub = df[df['scheduler']==sched].sort_values(x_col)
        ax.plot(sub[x_col], sub[y_col], label=st['label'], color=st['color'],
                marker=st['marker'], linestyle=st['linestyle'], linewidth=st['linewidth'], markersize=st['markersize'])
    ax.set_xlabel('Arrival Rate (k req/s)', fontsize=12)
    ax.set_ylabel(ylabel, fontsize=12)
    ax.set_title(title, fontsize=12)
    ax.set_xticks(sorted(df[x_col].dropna().unique()))
    ax.legend(fontsize=10); ax.grid(True, linestyle='--', alpha=0.4)
    plt.tight_layout(); plt.savefig(out_path, dpi=150, bbox_inches='tight'); plt.close(fig)
    print('  [plot] ', out_path)

def main():
    paths = sys.argv[1:] if len(sys.argv)>=2 else [_auto_discover()]
    os.makedirs(OUTPUT_DIR, exist_ok=True)
    today = date.today().strftime('%Y%m%d')
    stem = 'benefit_controlplane_' + today
    df = _load_csv(paths)
    print('Loaded %d rows.' % len(df))
    print('Schedulers   :', sorted(df['scheduler'].dropna().unique()))
    print('Arrival rates:', sorted(df['arrival_rate_k'].dropna().unique()), 'k req/s')
    lbl = 'Distance ILP Ablation'
    sub = '(W=50: 30x mlu100+20x mlu270, SLO=250ms, profiler_het)'
    plot_metric(df,'arrival_rate_k','goodput_pct','Goodput (% within SLO)',
        lbl+': Goodput vs Load\n'+sub, os.path.join(OUTPUT_DIR, stem+'_goodput_vs_load.png'))
    plot_metric(df,'arrival_rate_k','goodput_rps','Goodput (req/s within SLO)',
        lbl+': Throughput vs Load\n'+sub, os.path.join(OUTPUT_DIR, stem+'_rps_vs_load.png'))
    plot_metric(df,'arrival_rate_k','avg_utilization_pct','Avg Worker Utilization (%)',
        lbl+': Utilization vs Load\n'+sub, os.path.join(OUTPUT_DIR, stem+'_utilization_vs_load.png'))
    pivot = df.pivot_table(index='arrival_rate_k', columns='scheduler', values='goodput_pct')
    pp = os.path.join(OUTPUT_DIR, stem+'_goodput_pct_pivot.csv')
    pivot.to_csv(pp)
    print('  [csv]  ', pp)
    print('\nGoodput_pct pivot:'); print(pivot.to_string()); print('\nDone.')

if __name__ == '__main__':
    main()
