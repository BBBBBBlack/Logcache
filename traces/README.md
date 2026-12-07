# Trace converters

This directory contains the `wc` and `wcMeta` converters from `TraceConvert`. Their entry points now accept input and output paths. The conversion format is unchanged. The local CMake file builds only these two targets.

| Target | Source | Purpose |
| --- | --- | --- |
| `wc` | `workload_convert.c` | Converts Twitter `clusterN.sort` CSV files into `clusterN.bin`. |
| `wcMeta` | `workload_convert2.c` | Converts five Meta `kvcache_traces_N` files into one binary file, sharing key IDs across the parts. |

The files in `hashmap/` implement the key-to-ID mapping. Each binary request is a 20-byte record: timestamp (4 bytes), key ID (8), packed key/value lengths (4), and packed operation/TTL (4), matching `benchmarks/trace_replay/reader.c`.

## Download traces

The same script supports Twitter and Meta. It downloads only the selected dataset; it does not fetch either full collection by default.

### Twitter

The [CMU directory](https://ftp.pdl.cmu.edu/pub/datasets/twemcacheWorkload/open_source/) provides `clusterN.sort.zst` and an SHA-1 manifest. Install `curl`, `zstd`, and `sha1sum`, then specify cluster IDs:

```sh
cd /path/to/Logcache
./traces/download_twitter_traces.sh 3
# Additional clusters: ./traces/download_twitter_traces.sh 3 26 45 50
```

The default directory is `traces/TwitterCacheTrace/`. The script verifies SHA-1 before extracting `clusterN.sort`, skips existing extracted files, and keeps the compressed files under `.downloads/`. Add `--remove-archives` to discard them after successful extraction.

### Meta KV 202401

The [CacheLib trace documentation](https://cachelib.org/docs/Cache_Library_User_Guides/Cachebench_FB_HW_eval/) identifies the public `kvcache/202401` dataset. Its five files are already CSV, so no decompression is needed:

```sh
./traces/download_twitter_traces.sh --meta
```

The default directory is `traces/MetaKV202401/`. The script downloads `kvcache_traces_1.csv` through `_5.csv` directly from the public S3 bucket, checks their sizes against HTTP `Content-Length`, and creates `kvcache_traces_1` through `_5` symbolic links for `wcMeta`. Meta does not publish the Twitter SHA-1 manifest, so this mode checks file size rather than a cryptographic digest. Existing CSV files with matching sizes are reused. The five files total about 52 GB; use `--output-dir DIR` to select a volume with enough space.

## Build

Run from the Logcache repository root. CMake puts both executables in `traces/build/`:

```sh
cd /path/to/Logcache
cmake -S traces -B traces/build
cmake --build traces/build --target wc wcMeta -j 2
```

## Run

Create the binary output directory before running. Both input directories below are the downloader defaults:

```sh
mkdir -p /mnt/data/segbin
./traces/build/wc --input-dir "$PWD/traces/TwitterCacheTrace" \
  --output-dir /mnt/data/segbin --cluster 3
./traces/build/wcMeta --input-dir "$PWD/traces/MetaKV202401" \
  --output /mnt/data/segbin/meta202401.bin
```

`wc --cluster N` reads `clusterN.sort` and writes `clusterN.bin`. Without `--cluster`, it processes the original default set: clusters 40, 41, 49, and 51. An existing `clusterN.bin` is overwritten. `wcMeta` reads `kvcache_traces_1` through `_5` from its input directory and **appends** to the file passed through `--output`; use a new output file for each full conversion to avoid duplicate records.

Both programs retain their original absolute paths when run without arguments. Run `./traces/build/wc --help` or `./traces/build/wcMeta --help` for their options. The artifact replay scripts default to `/mnt/data/segbin` and expect a file named `meta202401.bin`. Original CSV traces are not included here.
