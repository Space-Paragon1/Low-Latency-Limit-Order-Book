# The whole demo in one container, for hosts that run a single web service
# (Render's free plan; see deploy/README.md).  start.py runs the gateway, the
# bots and the dashboard; only the dashboard listens outside the container.
#
#   docker build -f deploy/render/Dockerfile -t lob-render .
#   docker run --rm -p 127.0.0.1:8080:10000 lob-render
FROM debian:12 AS build
RUN apt-get update \
 && apt-get install -y --no-install-recommends cmake ninja-build g++ \
 && rm -rf /var/lib/apt/lists/*
WORKDIR /src
COPY . .
# The C++ runtime is linked in: the Python image below does not carry it.
RUN cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release \
      -DLOB_BUILD_TESTS=OFF -DLOB_BUILD_BENCHMARKS=OFF \
      -DCMAKE_EXE_LINKER_FLAGS="-static-libstdc++ -static-libgcc" \
 && cmake --build build --target lob_gateway \
 && strip build/lob_gateway

FROM python:3.12-slim-bookworm
ENV PYTHONDONTWRITEBYTECODE=1 PYTHONUNBUFFERED=1 PYTHONPATH=/app PORT=10000
WORKDIR /app
COPY --from=build /src/build/lob_gateway /usr/local/bin/
COPY python/lobclient ./lobclient
COPY deploy/render/start.py ./
RUN useradd --system --no-create-home lob
USER lob
EXPOSE 10000/tcp
CMD ["python", "start.py"]
