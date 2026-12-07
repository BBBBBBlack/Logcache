# 实验结束后自动绘图

`artifact/exp1.sh` 至 `exp9.sh` 成功采集结果后，会调用本目录对应脚本生成 PDF。
绘图显式读取本次运行的汇总文件，不会自动读取本目录保留的旧参考 CSV。

## 执行

从仓库根目录运行，例如：

```bash
bash artifact/exp1.sh --traces 26,45 --repeat 3
bash artifact/exp2.sh --traces 26 --repeat 1
bash artifact/exp6.sh --traces 3,26,45 --repeat 3
bash artifact/exp8.sh --traces meta --repeat 3
bash artifact/exp9.sh --traces 26,45 --repeat 3
```

九个入口均支持 `--traces`（也接受 `--trace`）和 `--repeat`。
Exp1–8 仍支持环境变量 `REPEAT`；命令行 `--repeat` 优先。Exp6 默认仍为三次，但不再写死。
Exp9 使用命令行 `--repeat`。其他采集参数沿用原有接口。

PDF 写入本次结果目录的 `charts/`：默认是 `artifact/results/expN/charts/`。
Exp1–7 的 `OUT_DIR`、Exp8 的 `--out-dir` / `OUT_DIR`、Exp9 的 `--out-dir` 同时决定数据和图表位置。例如：

```bash
OUT_DIR=artifact/results/exp1_subset \
  bash artifact/exp1.sh --traces 26,45 --repeat 3
bash artifact/exp9.sh --traces 26 --repeat 2 \
  --out-dir artifact/results/exp9_subset
```

`DRY_RUN=1`（Exp1–8）或 `--dry-run`（Exp8/9）不绘图。
需要只采集数据时可以设置 `PLOT=0`；默认自动绘图。
采集或绘图失败时入口返回非零，已采集的数据保留；缺少绘图库会在实验开始前报错。
Exp5 的 `RESUME=1` 分支、Exp8 的 `--aggregate-only` 分支也会在成功后绘图。
Exp5 恢复时会核对完整重复次数，重新采集某容量时替换其旧行，避免重复计入。

## 绘图环境

本机已在 `artifact/.venv` 安装并验证 Matplotlib 3.10.9、NumPy 2.2.6。
迁移到其他机器后，从仓库根目录执行：

```bash
python3 -m venv artifact/.venv
artifact/.venv/bin/python -m pip install \
  -r artifact/pictures/requirements.txt
```

入口优先使用该虚拟环境，否则使用 `python3`；也可通过 `PLOT_PYTHON` 指定解释器。
当前绘图入口只需要 Matplotlib、NumPy，不再依赖 pandas/seaborn。
`.venv` 是本机依赖环境，已在 Git 中忽略，发布时应按上述命令重建。

## 对应关系

| 实验 | 论文图 | 被调用的绘图脚本 | PDF（实际运行到哪些容量，就输出哪些） |
|---|---|---|---|
| Exp1 | 图8 | `exp1/iops.py` | `iops-{wss,lm,sm}.pdf` |
| Exp2 | 图9 | `exp2/plot_normalized_iops_style.py` | `latency-{p50,p95}-{wss,lm,sm}.pdf` |
| Exp3 | 图10 | `exp3/missratio.py` | `missratio-{wss,lm,sm}.pdf` |
| Exp4 | 图11 | `exp4/plot_box_latency.py` | `fig_box_{get,hash_get,set,hash_set}.pdf` |
| Exp5 | 图13 | `exp5/plot_ablation.py` | `{iops,latency,missratio}-{wss,lm,sm}.pdf`；默认只有 LC |
| Exp6 | 图12左 | `exp6/iops.py` | `iops-mlog-memsens.pdf` |
| Exp7 | 图12右 | `exp7/iops.py` | `iops-mlog_num_wss.pdf` |
| Exp8 | 图14 | `exp8/plot_k_sweep.py` | `fig_k_sweep.pdf` |
| Exp9 | 图15 | `exp9/plot_metadata.py` | `anonrss-{avg,max}-{wss,lm,sm}.pdf`；默认只有 WSS，图15对应 avg-wss |

`artifact/scripts/plot_results.sh` 负责调用对应入口；`plot_common.py` 统一参数处理、统计和布局。
每次绘图还生成 `charts/plot_manifest.json`，记录输入路径、trace 顺序、所需重复次数、图尺寸，以及每个点的均值、标准差和有效样本数，便于核对。

## trace、repeat 如何影响图表

- 横轴、图例只包含本次选择且成功采集的 trace，保持 `--traces` 的顺序；不补入旧参考数据，也不把缺失项画成零。
- 图宽、标签倾斜角度、图例列数和纵轴范围随实际数据调整；少量 trace 仍保留最低可读宽度。
- `repeat` 不会被画成多组独立柱子。同一个 trace / 方法或变体 / 容量 / 扫描参数点按多次运行计算均值和样本标准差；一次重复时标准差为零。
- 图中标注每个点参与统计的运行次数。独立线程或日志数量扫描分开处理，不作为重复样本混合求平均。
- Exp2 使用 `overall_p50_ns` 和 `overall_p95_ns`，不再把平均延迟当作 P50，也不再只取第一行。
- Exp2/3 相对 Slab、Exp5 相对 Full、Exp9 相对 LogCache 归一化，均使用各自多次运行的均值；误差条是本方法标准差除以基线均值，不表示比值的置信区间。
- 若方法子集不含归一化基线，改画绝对值，并明确修改坐标轴标签。基线为零时该比值标为未定义，显示缺口。
- Exp4 通过本次 `latency_manifest.csv` 关联每个采样文件与 method、trace、容量、run、线程/日志配置，合并重复运行和容量绘制箱线图。使用完整样本计算分位数，上须为 P99；不再按 PID 排序推测容量，不先删除 P99 以上样本。
- Exp8 的零 GC / 零回收字节用例不计入效率均值；图中留缺口，清单记录有效运行数，不再把零 GC 人为改成 100% 效率。
- Exp9 仍是匿名 RSS，包含对象和运行时分配，不是论文表 II 的精确元数据统计。

绘图会检查重复 run、失败状态及完整的 `1..repeat` 集合，防止错误求平均。
同目录重跑会覆盖同名图，并清理由此前本绘图流程清单记录、但本次不再生成的旧 PDF；其他文件不删除。

## 仅重新绘图

已有本次实验汇总时，无需重新回放：

```bash
artifact/.venv/bin/python artifact/pictures/exp2/plot_normalized_iops_style.py \
  --input artifact/results/exp2/summary.csv \
  --out-dir artifact/results/exp2/charts \
  --traces 26,45 --repeat 3
```

各入口均支持 `--input`、`--out-dir`、`--traces`、`--repeat`；也兼容 `INPUT_CSV`。
不传 trace/repeat 时按输入文件实际内容绘图；传入 repeat 会校验次数，不会重采集或只截取前几次。
默认输入统一为 `artifact/results/expN/summary.csv`，Exp8 为 `summary_k_sweep.csv`。
本目录 Exp2、5、8、9 的参考 CSV 保留原样，只有显式 `--input` 指向它们时才会读取。

Exp4 默认读取同一结果目录下的 `latency_manifest.csv` 和 `latency_csv/`；自定义采样目录可传 `--latency-dir`，或在执行 Exp4 时设置 `LAT_CSV_DIR`。
`exp4/preprocess_latency.py` 是可选 CSV 导出工具，也使用 manifest；自动绘图无需运行它。
旧样本没有 manifest 时不能可靠还原 run/容量，应重新运行 Exp4，不能用 PID 排序替代。

图12组合图需要两组实验都已完成，因此不自动从另一组历史结果拼接。可显式生成：

```bash
artifact/.venv/bin/python artifact/pictures/exp6/plot_sensitivity_combined.py \
  --mem-input artifact/results/exp6/summary.csv \
  --log-input artifact/results/exp7/summary.csv \
  --traces 3,26,45,50 \
  --out-dir artifact/results/exp6/charts
```

组合脚本默认使用两份结果的共同 trace，输出 `fig_sensitivity_combined.pdf`。
两组重复次数不同仍可各自求均值；如传 `--repeat`，则要求两组都满足该次数。
