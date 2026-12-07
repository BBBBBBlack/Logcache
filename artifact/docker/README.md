# LogCache artifact Docker image

Build from the repository root, on the machine where the replay binaries will run:

```bash
docker build -f artifact/docker/Dockerfile -t logcache-artifact:local .
```

The image contains the source, four base replay configurations, `build_o3`,
`build_trace_lat`, `build_o3_obs`, and the Python plotting environment.
The repository-root `.dockerignore` (also mirrored by the Dockerfile-specific
ignore file) keeps host builds, old results,
large scratch files, and raw traces out of the build context. Exp4, Exp5,
and Exp8 create their own CMake builds in `artifact/build` at runtime.

Open the container from the repository root. The wrapper builds the image
only when absent and mounts the traces and output directories:

```bash
bash artifact/docker/run.sh
```

Then run an experiment inside the container:

```bash
bash artifact/docker/experiment.sh exp1 --traces 26 --repeat 1
```

Use `exp2` through `exp9` for the other experiments. The experiment helper
passes options through unchanged. Exit the shell to stop the container.
To rebuild the image after source or Dockerfile changes, open it with
`bash artifact/docker/run.sh --rebuild`.

`ARTIFACT_TRACE_DIR` changes the host trace directory.
`ARTIFACT_DOCKER_IMAGE` sets the image tag. The defaults mount
`/mnt/data/segbin` read-only and put CSVs, logs, PDFs, and experiment-specific
builds under `artifact/docker-output/` on the host. This directory is ignored
by Git and excluded from the Docker build context. An existing image is reused
as-is until `--rebuild` is specified.

The equivalent direct Docker commands are:

```bash
docker build -f artifact/docker/Dockerfile -t logcache-artifact:local .
mkdir -p artifact/docker-output/build artifact/docker-output/results
docker run --rm -it \
  --user "$(id -u):$(id -g)" \
  --mount type=bind,src=/mnt/data/segbin,dst=/mnt/data/segbin,readonly \
  --mount type=bind,src="$PWD/artifact/docker-output/build",dst=/workspace/artifact/build \
  --mount type=bind,src="$PWD/artifact/docker-output/results",dst=/workspace/artifact/results \
  logcache-artifact:local
# Run the following command inside the container:
bash artifact/docker/experiment.sh exp1 --traces 26 --repeat 1
```

The four configurations under `artifact/docker/config/` were copied from
this workspace's `build_o3/benchmarks/` on 2026-12-07. Review them alongside
`artifact/docker/Dockerfile` when preparing a release. The image is built
with `-march=native`/AVX2 options in the LogCache targets, so a prebuilt image
is tied to the build machine's CPU features. Build on the target machine if
CPU compatibility is uncertain. The production traces and previous results
are not bundled in the image.

A reduced trace run checks the container workflow but does not establish
agreement with paper performance. The capacity differences documented in
`artifact/paper/artifact.tex` apply equally inside Docker.
