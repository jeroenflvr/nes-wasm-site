# Builds nes-site: a single static binary that serves the NES emulator site.
#   make                      build ./nes-site
#   make run                  build and serve on http://localhost:8080/
#   make MESEN_DIST=/path     use another build of Mesen's Wasm/dist folder
#   make GAMES=/path          embed the games from another folder (default: games)

MESEN_DIST ?= /mnt/share/dengie-shared/MesenCE/Wasm/dist
GAMES ?= games
BUILD := build
BIN := nes-site

CXX ?= g++
CXXFLAGS ?= -O2 -std=c++17 -Wall -Wextra -pthread
LDFLAGS ?= -static -pthread -s

ASSET_INPUTS := web/index.html web/login.html $(wildcard $(MESEN_DIST)/*.js) $(MESEN_DIST)/mesen-nes-core.wasm tools/embed.py \
	$(wildcard $(GAMES) $(GAMES)/*)

.PHONY: all run clean

all: $(BIN)

$(BUILD)/assets.gen.cpp: $(ASSET_INPUTS)
	@mkdir -p $(BUILD)
	python3 tools/embed.py --web web --dist $(MESEN_DIST) --games $(GAMES) --out $(BUILD)

$(BUILD)/%.o: src/%.cpp src/assets.h src/http.h src/store.h src/auth.h
	@mkdir -p $(BUILD)
	$(CXX) $(CXXFLAGS) -Isrc -c $< -o $@

$(BUILD)/assets.gen.o: $(BUILD)/assets.gen.cpp src/assets.h
	$(CXX) $(CXXFLAGS) -Isrc -c $< -o $@

$(BIN): $(BUILD)/server.o $(BUILD)/store.o $(BUILD)/auth.o $(BUILD)/assets.gen.o
	$(CXX) $^ $(LDFLAGS) -o $@

run: $(BIN)
	./$(BIN)

clean:
	rm -rf $(BUILD) $(BIN)

# Uploaded games and saves are in ./data by default (./nes-site -d DIR): `make clean` doesn't touch them
