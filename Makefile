SDK ?= ../calcite/plugins/sdk
CLANG ?= clang
EXPORTS = plugin_abi on_load on_call on_unload

build/ridgeline.wasm: ridgeline.c entry.s flight.h terrain.h encode.h plugin.toml $(SDK)/include/calcite_v1.h
	mkdir -p build
	$(CLANG) $(CPPFLAGS) --target=wasm32 -std=c11 -O3 -mbulk-memory -Wall -Wextra -Werror -nostdlib -ffreestanding \
	    -I$(SDK)/include -Wl,--no-entry -Wl,--export-memory \
	    $(foreach entry,$(EXPORTS),-Wl,--export=calcite_v1_$(entry)) $< entry.s -o $@
	cp plugin.toml build/ridgeline.toml

.PHONY: test test-bake
test: build/ridgeline.wasm
	node test.mjs

build/bake: bake.c ridgeline.c flight.h terrain.h encode.h $(SDK)/include/calcite_v1.h
	mkdir -p build
	$(CLANG) -std=c11 -O3 -Wall -Wextra -Werror -I$(SDK)/include -ffunction-sections -fdata-sections \
	    -Wl,--gc-sections bake.c -lz -lzstd -o $@

test-bake: build/ridgeline.wasm build/bake
	node test.mjs --bake
	python3 -B test_flight.py
