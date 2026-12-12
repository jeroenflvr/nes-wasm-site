# nes-site

A fast NES emulator website: Mesen's WebAssembly core (`/mnt/share/dengie-shared/MesenCE/Wasm`) in a vintage NES-styled page, served by a single static C++ binary with every file embedded.

- **Page**: one HTML file with inline CSS and ~50 lines of JS (plus Mesen's player). Options: a **game selector** (the embedded games), **LOAD** (or drag & drop a ROM) and **MUTE** (or press `M`, remembered between visits). Battery saves are kept in IndexedDB.
- **Desktop**: arrows, `X` = A, `Z` = B, `Enter` = Start, right `Shift` = Select. Gamepads work too.
- **Touch devices**: an NES controller is drawn below the screen (portrait) or beside it (landscape). Multi-touch, and sliding a finger between buttons works.
- **Server**: dependency-free HTTP/1.1, statically linked. Files are precompressed at build time (brotli -q 11 and gzip -9) and served from memory; the emulator files live under `/v/<content hash>/` with `immutable` caching, `index.html` is revalidated with its ETag. The page gets a strict Content-Security-Policy (inline code allowed by hash only).

Transfer size of a first visit: ~770 KB with brotli (the wasm core is ~750 KB of that). Repeat visits: one 304.

## Build and run

Requires `g++` with static libraries, `python3`, `make`, and optionally `brotli` (without it only gzip is used). The Mesen core must be built first (`make -C /mnt/share/dengie-shared/MesenCE/Wasm`).

```sh
make                 # -> ./nes-site (single static binary)
./nes-site           # http://localhost:8080/   options: -p PORT (or $PORT), -a ADDRESS
make MESEN_DIST=/other/MesenCE/Wasm/dist   # use another build of the core
make GAMES=/path/to/roms                   # embed games from another folder (default: games/)
```

Sound requires a secure origin (HTTPS or `localhost`) for the AudioWorklet; elsewhere the player falls back to the older ScriptProcessor. Put the binary behind a TLS-terminating proxy for public use.

## Layout

| Path | |
| --- | --- |
| `web/index.html` | The page. `{{V}}` is replaced by the version hash of the emulator files. |
| `games/` | Games embedded in the binary (`.nes`, `.fds`, `.nsf`, `.zip`...), listed in the selector by file name (`super-mario-bros-2.nes` -> SUPER MARIO BROS 2). Served from `/g/<content hash>/<file>`, cached forever. Rebuild after adding or removing files. |
| `src/server.cpp` | The HTTP server. |
| `tools/embed.py` | Compresses the files, computes the CSP hashes and generates `build/assets.gen.cpp` (`.incbin`). |

Mesen is GPL v3; distributing this binary means distributing the GPL'd core with it.
