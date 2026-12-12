# syntax=docker/dockerfile:1

# Stage 1: build Mesen's WebAssembly core (Wasm/dist) from the MesenCE repository.
# ADD of a git URL resolves the ref on every build, so a new commit on the branch rebuilds the core.
FROM emscripten/emsdk:7.0.5 AS mesen
ARG MESEN_REPO=https://github.com/jeroenflvr/MesenCE.git
ARG MESEN_REF=feat/wasm-nes
ADD --keep-git-dir=false ${MESEN_REPO}#${MESEN_REF} /mesen
RUN make -C /mesen/Wasm -j"$(nproc)"

# Stage 2: build the static binary
FROM debian:trixie-slim AS build
RUN apt-get update \
	&& apt-get install -y --no-install-recommends g++ make python3 brotli \
	&& rm -rf /var/lib/apt/lists/*
WORKDIR /src
COPY --from=mesen /mesen/Wasm/dist /mesen-dist
COPY Makefile ./
COPY src src
COPY tools tools
COPY web web
COPY games games
RUN make MESEN_DIST=/mesen-dist

# Stage 3: just the binary
FROM scratch
COPY --from=build /src/nes-site /nes-site
EXPOSE 8080
VOLUME /data
ENTRYPOINT ["/nes-site", "-a", "0.0.0.0", "-p", "8080", "-d", "/data"]
