# Multi-stage minimal Linux build for ReplayFold (unverified locally: Docker unavailable on this host).
# Example non-root execution with bounded resources:
#   docker build -f Containerfile -t replayfold:0.1.0-rc .
#   docker run --rm --read-only --network=none --cpus=1 --memory=256m \
#     --pids-limit=64 --user 10001:10001 \
#     replayfold:0.1.0-rc --version

FROM debian:bookworm-slim AS build

RUN apt-get update && apt-get install -y --no-install-recommends \
      ca-certificates cmake g++ ninja-build python3 \
    && rm -rf /var/lib/apt/lists/*

WORKDIR /src
COPY CMakeLists.txt CMakePresets.json ./
COPY include/ include/
COPY src/ src/
COPY tests/ tests/
COPY tools/ tools/
COPY schemas/ schemas/

RUN cmake --preset linux-gcc-release \
    && cmake --build --preset linux-gcc-release \
    && ctest --preset linux-gcc-release \
    && REPLAYFOLD_BIN=/src/build/linux-gcc-release/replayfold \
       python3 -m unittest discover -s tests -p "test_*.py" -v

FROM debian:bookworm-slim AS runtime

RUN groupadd --gid 10001 replayfold \
    && useradd --uid 10001 --gid 10001 --create-home --shell /usr/sbin/nologin replayfold

COPY --from=build /src/build/linux-gcc-release/replayfold /usr/local/bin/replayfold
COPY --from=build /src/schemas /usr/local/share/replayfold/schemas

USER 10001:10001
WORKDIR /tmp
ENTRYPOINT ["/usr/local/bin/replayfold"]
CMD ["--help"]
