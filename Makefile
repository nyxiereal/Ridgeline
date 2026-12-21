SDK ?= ../calcite/plugins/sdk
CLANG ?= clang
EXPORTS = plugin_abi on_load on_call on_unload

build/ridgeline.wasm: ridgeline.c terrain.h encode.h plugin.toml $(SDK)/include/calcite_v1.h
	mkdir -p build
	$(CLANG) $(CPPFLAGS) --target=wasm32 -std=c11 -O3 -mbulk-memory -Wall -Wextra -Werror -nostdlib -ffreestanding \
	    -I$(SDK)/include -Wl,--no-entry -Wl,--export-memory \
	    $(foreach entry,$(EXPORTS),-Wl,--export=calcite_v1_$(entry)) $< -o $@
	cp plugin.toml build/ridgeline.toml

.PHONY: test
test: build/ridgeline.wasm
	node test.mjs
