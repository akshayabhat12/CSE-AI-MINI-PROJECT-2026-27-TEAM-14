FROM ubuntu:24.04 AS build
RUN apt-get update && apt-get install -y --no-install-recommends g++ cmake make libsqlite3-dev \
    && rm -rf /var/lib/apt/lists/*
WORKDIR /src
COPY . .
RUN cmake -S . -B build -DBUILD_TESTS=OFF && cmake --build build -j --target streamx loadgen

FROM ubuntu:24.04
# ffmpeg + bash are needed for "add a video" on the Server Dashboard (tools/encode.sh)
RUN apt-get update && apt-get install -y --no-install-recommends libsqlite3-0 curl ffmpeg bash \
    && rm -rf /var/lib/apt/lists/*
WORKDIR /app
COPY --from=build /src/build/streamx /src/build/loadgen /app/
COPY web ./web
COPY media ./media
COPY traces ./traces
COPY tools/encode.sh ./tools/encode.sh
EXPOSE 8080
CMD ["/app/streamx", "--root", "/app", "--db", "/data/streamx.db"]
