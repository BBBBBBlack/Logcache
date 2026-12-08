# License Inventory

LogCache, including the third-party components listed below, is
distributed as a combined work under the GNU General Public License
v3.0 (GPL-3.0). See the root [`LICENSE`](LICENSE) file.

Third-party components keep their original licenses and copyright
notices, as listed below.

## Third-Party Components

| Component | License | License or notice file |
|---|---|---|
| FINEdex | GPL-3.0 | [`src/storage/mlog/FINEdex/LICENSE`](src/storage/mlog/FINEdex/LICENSE) |
| ccommon | Apache-2.0 | [`deps/ccommon/LICENSE`](deps/ccommon/LICENSE) |


## Trace Data

The evaluation traces are not included in this repository or in the
Docker image. The scripts in [`traces/`](traces/) download them from
their providers, and their use is governed by the providers' licenses:

| Data set | License | Source |
|---|---|---|
| Twitter cache traces (clusters 3, 7, 26, 34, 45, 50) | CC BY 4.0 | [twitter/cache-trace](https://github.com/twitter/cache-trace) |
| Meta KV Cache 202401 | Apache-2.0 (CacheLib license) | [CacheLib trace collection](https://cachelib.org/docs/Cache_Library_User_Guides/Cachebench_FB_HW_eval/) |