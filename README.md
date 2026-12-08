# LogCache: TTL-Aware Log-Structured Caching for Small Key-Value Objects

This repository contains the LogCache implementation, the Segcache/Slab/LHD baselines, trace conversion tools, and scripts for reproducing Experiments 1--9 (Figures 8--15). The paper and artifact appendix are in `artifact/paper/`.

## Requirements

The paper's evaluation environment and the tested tools are:

- Ubuntu 22.04.5 LTS, Linux kernel 5.15.0
- GCC/G++ 11.4.0, CMake 3.22.1, GNU Make
- Python 3.10.13 with `venv`, GNU Awk 5.1.0
- `matplotlib==3.10.9`, `numpy==2.2.6` for plotting
- `curl`, `zstd`, `sha1sum` for downloading and preparing raw traces
- Docker Engine (tested with 29.1.3) for the container route

The preconfigured evaluation server already has the replay and plotting environment. The Docker image builds the replay binaries and installs the Python plotting dependencies. No GPU is required.

## Machine

The paper reports the following evaluation platform:

| Component | Specification |
| --- | --- |
| Operating system | Ubuntu 22.04.5 LTS, Linux 5.15.0 |
| CPU | Two Intel Xeon Gold 5218 CPUs, 32 cores total, 2.30 GHz |
| System memory | 256 GB |
| Storage | 1 TB NVMe SSD |
| GPU | Not required |

Performance measured on another machine may differ.

## Installation

### Preconfigured server

The source, replay binaries, configurations, plotting dependencies, and converted traces are already installed. Access instructions will be provided through the HPCA submission system. After connecting, open a terminal in the preinstalled repository checkout.

### Source and Docker

Clone this GitHub repository and enter its root directory. Install Docker and the host-side trace preparation tools listed above. The raw trace data is not bundled with the source or image. All commands below run from the repository root.

The artifact uses Twitter clusters 3, 7, 26, 34, 45, and 50 from the [CMU open-source collection](https://ftp.pdl.cmu.edu/pub/datasets/twemcacheWorkload/open_source/) and the five CSV parts of [Meta KV 202401](https://cachelib.org/docs/Cache_Library_User_Guides/Cachebench_FB_HW_eval/). Prepare the converted replay traces on the host:

```bash
data_root="$HOME/logcache-data"
mkdir -p "$data_root"/{twitter,meta,segbin}

bash traces/download_twitter_traces.sh \
  --output-dir "$data_root/twitter" \
  3 7 26 34 45 50
bash traces/download_twitter_traces.sh \
  --meta --output-dir "$data_root/meta"

cmake -S traces -B traces/build
cmake --build traces/build --target wc wcMeta -j 8
for n in 3 7 26 34 45 50; do
  traces/build/wc \
    --input-dir "$data_root/twitter" \
    --output-dir "$data_root/segbin" \
    --cluster "$n"
done
traces/build/wcMeta \
  --input-dir "$data_root/meta" \
  --output "$data_root/segbin/meta202401.bin"
```

Run the conversion into a new output directory; `wcMeta` appends to an existing output file. The seven converted traces occupy about 99.1 GiB. See [traces/README.md](traces/README.md) for download options and the binary format.

### Code structure

```text
Logcache/
├── src/storage/mlog/       LogCache implementation
├── src/storage/{seg,slab,LHD}/  baseline caches
├── benchmarks/             trace replay programs
├── deps/                   third-party build dependency
├── traces/                 Twitter/Meta download and conversion
├── scripts/                capacity table and shared data
└── artifact/
    ├── exp1.sh ... exp9.sh  experiment entry points
    ├── scripts/            common runners and result processing
    ├── pictures/           plotting scripts
    ├── docker/             image and container launch
    └── paper/              paper and artifact appendices
```

## How to run

### On the preconfigured server

From the preinstalled repository root:

```bash
bash artifact/exp1.sh --traces 26 --repeat 1
```

Replace `exp1` with `exp2` through `exp9`. Results are written under `artifact/results/expN/`.

### With Docker

From the source directory on your own Linux machine, point the wrapper at the converted trace directory. It builds the image if absent and opens a container shell:

```bash
ARTIFACT_TRACE_DIR="$HOME/logcache-data/segbin" \
  bash artifact/docker/run.sh
# Inside the container:
bash artifact/docker/experiment.sh exp1 \
  --traces 26 --repeat 1
```

Use `bash artifact/docker/run.sh --rebuild` to rebuild after source changes. The wrapper mounts traces read-only. Results are saved on the host under `artifact/docker-output/results/expN/`. See [artifact/docker/README.md](artifact/docker/README.md) for container options.

## Artifact Evaluation

### Testbed platform

A preconfigured physical server is available for reviewers. Connection instructions will be provided through the HPCA submission system. Reviewers may also use the source and Docker route on their own machine.

### Evaluation workflow

1. Choose a trace and repetition count. A short run is `--traces 26 --repeat 1`; omit these options for the script defaults.
2. Run the desired `artifact/expN.sh` on the preconfigured server, or `artifact/docker/experiment.sh expN` inside Docker.
3. Inspect `summary.csv`, logs, and PDF figures in that route's `expN` results directory. Exp#4 also writes latency CSVs; Exp#8 writes a `summary_k_sweep.csv` file.
4. Compare the resulting figures with Figures 8--15 in [the paper](artifact/paper/LogCache.pdf).

| Experiment | Paper figure | Evaluation |
| --- | --- | --- |
| Exp#1 | Figure 8 | Hit-only throughput |
| Exp#2 | Figure 9 | P50/P95 latency |
| Exp#3 | Figure 10 | Miss ratio |
| Exp#4 | Figure 11 | Per-operation latency breakdown |
| Exp#5 | Figure 13 | Component ablation |
| Exp#6 | Figure 12 (left) | Heap capacity versus throughput |
| Exp#7 | Figure 12 (right) | Log count versus throughput |
| Exp#8 | Figure 14 | EHR candidate count versus GC behavior |
| Exp#9 | Figure 15 | Runtime memory |

The plotting scripts run after each experiment and place PDFs under the corresponding `charts/` directory. Supported trace choices and repeat counts are documented in [the artifact appendix](artifact/paper/artifact.tex).

### Expected runtime

Preparation time: `xx`. Full reproduction time: `xx`. Runtime depends on selected traces, cache capacities, repetition count, and host hardware.

### Notes

Run performance experiments one at a time to avoid interference. The Docker image contains no production trace data; `ARTIFACT_TRACE_DIR` selects the host directory mounted into the container. Unconfirmed preparation and runtime estimates are marked `xx`.
