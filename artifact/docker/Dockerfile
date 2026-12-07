FROM ubuntu:22.04

ENV DEBIAN_FRONTEND=noninteractive \
    PYTHONDONTWRITEBYTECODE=1

RUN apt-get update && apt-get install -y --no-install-recommends \
    build-essential cmake gawk python3 python3-venv ca-certificates \
    && rm -rf /var/lib/apt/lists/*

WORKDIR /workspace
COPY . /workspace

RUN python3 -m venv artifact/.venv \
    && artifact/.venv/bin/python -m pip install --no-cache-dir \
       -r artifact/pictures/requirements.txt

RUN cmake -S . -B build_o3 -DCMAKE_BUILD_TYPE=Release \
        -DTRACE_BOX_LATENCY=OFF \
    && cmake --build build_o3 --target \
       trace_replay_mlog trace_replay_seg trace_replay_slab trace_replay_LHD -j 8

RUN cmake -S . -B build_trace_lat -DCMAKE_BUILD_TYPE=Release \
        -DTRACE_BOX_LATENCY=ON -DTRACE_BOX_LATENCY_SAMPLE_SHIFT=10 \
    && cmake --build build_trace_lat --target \
       trace_replay_mlog trace_replay_seg trace_replay_slab trace_replay_LHD -j 8

RUN cmake -S . -B build_o3_obs -DCMAKE_BUILD_TYPE=Release \
        -DTRACE_BOX_LATENCY=OFF \
        "-DCMAKE_C_FLAGS_RELEASE=-O3 -DNDEBUG -DMLOG_BOTTLENECK_OBSERVE=1" \
    && cmake --build build_o3_obs --target trace_replay_mlog -j 8

RUN mkdir -p artifact/build artifact/results \
    && for build_dir in build_o3 build_trace_lat build_o3_obs; do \
      cp artifact/docker/config/trace_replay_*.conf "$build_dir/benchmarks/"; \
    done

CMD ["bash"]
