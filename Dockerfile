# syntax=docker/dockerfile:1
#
# lob_gateway in a small runtime image.
#
#   docker build -t lob-gateway .
#   docker run --rm -p 9000:9000 lob-gateway                      # order entry on :9000
#   docker run --rm -p 9000:9000 lob-gateway --bind 0.0.0.0 --port 9000 --md 239.1.1.1:30001
#   echo 'my-token' | docker run -i --rm lob-gateway --hash-token  # for a users file
#
# Arguments replace the default CMD; keep --bind 0.0.0.0 so the port is
# reachable from outside the container.  `docker stop` sends SIGTERM, which
# the gateway handles as a clean shutdown.

# ── Build ─────────────────────────────────────────────────────────────────────
FROM debian:12 AS build
RUN apt-get update \
 && apt-get install -y --no-install-recommends cmake ninja-build g++ \
 && rm -rf /var/lib/apt/lists/*
WORKDIR /src
COPY CMakeLists.txt CMakePresets.json ./
COPY cmake cmake
COPY include include
COPY src src
COPY apps apps
RUN cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release \
        -DLOB_BUILD_TESTS=OFF -DLOB_BUILD_BENCHMARKS=OFF \
 && cmake --build build \
 && cmake --install build --prefix /opt/lob --strip

# ── Runtime ───────────────────────────────────────────────────────────────────
FROM debian:12-slim
RUN useradd --system --no-create-home --shell /usr/sbin/nologin lob
COPY --from=build /opt/lob/bin/lob_gateway /opt/lob/bin/lob_main /usr/local/bin/
USER lob
EXPOSE 9000/tcp
ENTRYPOINT ["lob_gateway"]
CMD ["--bind", "0.0.0.0", "--port", "9000"]
