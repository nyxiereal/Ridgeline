SDK ?= ../calcite/plugins/sdk
CLANG ?= clang
HEADERS = terrain.h session.h changes.h encode.h lz4.h column.h zframe.h lss.h flight.h players.h
# The Aragonite storage plugin's source folder, for a baker that reads worlds it keeps too.
ARAGONITE ?=
ARAGONITE_FLAGS = $(if $(ARAGONITE),-DARAGONITE -D_GNU_SOURCE -Wno-psabi -I$(ARAGONITE) $(ARAGONITE)/tools/reader.c $(ARAGONITE)/src/store.c $(ARAGONITE)/src/codec.c)
EXPORTS = plugin_abi on_load on_call on_unload

build/ridgeline.wasm: ridgeline.c entry.s $(HEADERS) plugin.toml $(SDK)/include/calcite_v1.h
	mkdir -p build
	$(CLANG) $(CPPFLAGS) --target=wasm32 -std=c11 -O3 -mbulk-memory -Wall -Wextra -Werror -nostdlib -ffreestanding \
	    -I$(SDK)/include -Wl,--no-entry -Wl,--export-memory \
	    $(foreach entry,$(EXPORTS),-Wl,--export=calcite_v1_$(entry)) $< entry.s -o $@
	cp plugin.toml build/ridgeline.toml

.PHONY: test test-bake
test: build/ridgeline.wasm
	node test.mjs
	node test_lods.mjs

build/bake: bake.c ridgeline.c $(HEADERS) $(SDK)/include/calcite_v1.h
	mkdir -p build
	$(CLANG) -std=c11 -O3 -Wall -Wextra -Werror -I$(SDK)/include -ffunction-sections -fdata-sections \
	    -Wl,--gc-sections bake.c $(ARAGONITE_FLAGS) -lz -lzstd -o $@

test-bake: build/ridgeline.wasm build/bake
	node test.mjs --bake
	node test_lods.mjs --bake
	python3 -B test_flight.py
