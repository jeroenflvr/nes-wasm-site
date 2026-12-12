# nes-site

A fast NES emulator website: Mesen's WebAssembly core (`/mnt/share/dengie-shared/MesenCE/Wasm`) in a vintage NES-styled page, served by a single static C++ binary with every file embedded.

- **Page**: one HTML file with inline CSS and a little JS (plus Mesen's player). Options: a **game selector** (embedded + uploaded games), **LOAD** (or drag & drop a ROM), **SHARE** (shown after loading a game from the device) and **MUTE** (or press `M`, remembered between visits).
- **Sharing**: SHARE uploads the loaded game under a name of your choice so everyone can pick it. Names are unique (case and punctuation are ignored: "Pac Man" = `pac-man`); a taken name asks for another one. Max 1 MB per game, max 1000 uploaded games. Nothing can be deleted from the web.
- **Saves / high scores**: games with a save battery (high score tables, save slots) keep their save on the server, shared by everyone: one save per game, the last player to save wins. Games opened from the device and not shared keep their saves in the browser (IndexedDB). Games without a battery (Pac-Man, SMB2...) lose their scores when turned off, like on the real console.
- **Password (optional)**: set `SITE_PASSWORD` and every visitor first gets an NES-style "ENTER PASSWORD" screen (a plain form, no JS). Logging in sets a cookie for a year; changing the password logs everyone out. Light protection only: use HTTPS if the password matters, as it is sent in clear over HTTP. Unset or empty = open site.
- **Desktop**: arrows, `X` = A, `Z` = B, `Enter` = Start, right `Shift` = Select. Gamepads work too.
- **Touch devices**: an NES controller is drawn below the screen (portrait) or beside it (landscape). Multi-touch, and sliding a finger between buttons works.
- **Server**: dependency-free HTTP/1.1, statically linked. Files are precompressed at build time (brotli -q 11 and gzip -9) and served from memory; the emulator files live under `/v/<content hash>/` with `immutable` caching, `index.html` is revalidated with its ETag. The page gets a strict Content-Security-Policy (inline code allowed by hash only).

Transfer size of a first visit: ~770 KB with brotli (the wasm core is ~750 KB of that). Repeat visits: one 304.

## Build and run

Without Docker: requires `g++` with static libraries, `python3`, `make`, optionally `brotli` (without it only gzip is used), and a built Mesen core: `make -C <MesenCE>/Wasm` with the Emscripten SDK, then point `MESEN_DIST` at its `dist` folder.

```sh
make                 # -> ./nes-site (single static binary)
./nes-site           # http://localhost:8080/   options: -p PORT (or $PORT), -a ADDRESS, -d DATA_DIR (default: data)
SITE_PASSWORD=secret ./nes-site               # require a password
make MESEN_DIST=/other/MesenCE/Wasm/dist   # use another build of the core
make GAMES=/path/to/roms                   # embed games from another folder (default: games/)
```

## Docker

```sh
mkdir -p data                      # storage for uploaded games and saves, owned by you
docker compose up -d --build       # builds the image (a ~10 MB scratch image) and serves on :8080
PORT=9000 docker compose up -d     # another port
echo SITE_PASSWORD=secret > .env   # require a password (picked up by docker compose)
MESEN_REF=<branch|tag|commit> docker compose build # build the core from another ref
```

The image build fetches [jeroenflvr/MesenCE](https://github.com/jeroenflvr/MesenCE) (branch `feat/wasm-nes` by default, set `MESEN_REPO`/`MESEN_REF` to change) and compiles the WebAssembly core with `emscripten/emsdk:7.0.5`, so nothing needs to be installed or built on the host. The branch is checked on every build: a new commit rebuilds the core, otherwise it comes from the cache. A full build takes a couple of minutes. The container runs as uid/gid 1000 by default so the files in `./data` belong to you; set `UID`/`GID` in the environment or a `.env` file if yours differ.

## Data folder

| Path | |
| --- | --- |
| `data/games/<name>.<ext>` | Uploaded games. Delete one by removing its file: it disappears from the list right away. |
| `data/saves/<name>.sav` | Shared saves (all of the game's save files, packed). Remove to reset a game's high scores. |

Sound requires a secure origin (HTTPS or `localhost`) for the AudioWorklet; elsewhere the player falls back to the older ScriptProcessor. Put the binary behind a TLS-terminating proxy for public use.

## Layout

| Path | |
| --- | --- |
| `web/index.html` | The page. `{{V}}` is replaced by the version hash of the emulator files. |
| `games/` | Games embedded in the binary (`.nes`, `.fds`, `.nsf`, `.zip`...), listed in the selector by file name (`super-mario-bros-2.nes` -> SUPER MARIO BROS 2). Served from `/g/<content hash>/<file>`, cached forever. Rebuild after adding or removing files. |
| `src/server.cpp` | The HTTP server. |
| `web/login.html` | The password page (only used with `SITE_PASSWORD`). |
| `src/auth.cpp` | Password check and login cookie. |
| `src/store.cpp` | Uploads and saves: `GET /api/games`, `PUT /api/games/<name>`, `GET /u/<file>`, `GET`/`PUT /api/saves/<game>`. |
| `tools/embed.py` | Compresses the files, computes the CSP hashes and generates `build/assets.gen.cpp` (`.incbin`). |

Mesen is GPL v3; distributing this binary means distributing the GPL'd core with it.
