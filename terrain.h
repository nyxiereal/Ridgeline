// Anvil snapshots use named roots. Event compounds omit the root name.
typedef struct {
    const uint8_t *p;
    unsigned n;
} Text;
typedef struct {
    Text name, value;
    unsigned next, type, count;
} Tag;
static Tag chunk_tags[65536], *tags = chunk_tags;
static unsigned capacity = 65536;
static unsigned ntags;
static uint8_t snapshot[4194304];
static const uint8_t *cursor, *limit;
static int bad;

static uint64_t word(const void *p) {
    uint64_t value;
    memcpy(&value, p, 8);
    return value;
}

static int equal(Text a, Text b) {
    if (a.n != b.n)
        return 0;
    unsigned i = 0;
    for (; i + 8 <= a.n; i += 8)
        if (word(a.p + i) != word(b.p + i))
            return 0;
    for (; i < a.n; i++)
        if (a.p[i] != b.p[i])
            return 0;
    return 1;
}
#define IS(t, s) equal(t, (Text){TEXT(s)})

static Text take(unsigned n) {
    if (bad || n > (unsigned)(limit - cursor)) {
        bad = 1;
        return (Text){0};
    }
    cursor += n;
    return (Text){cursor - n, n};
}

static unsigned number(unsigned n) {
    Text t = take(n);
    return read_be(t.p, t.n);
}

static Text utf(void) { return take(number(2)); }

static unsigned parse(unsigned type, Text name, unsigned depth) {
    if (bad || depth > 48 || ntags >= capacity || !type || type > 12) {
        bad = 1;
        return 0;
    }
    unsigned index = ntags++;
    Tag *t = &tags[index];
    t->name = name;
    t->type = type;
    t->count = 0;
    t->value = (Text){0};
    static const unsigned widths[] = {0, 1, 2, 4, 8, 4, 8, 1, 0, 0, 0, 4, 8};
    if (type == 10) {
        unsigned child;
        while (!bad && (child = number(1))) {
            parse(child, utf(), depth + 1);
            t->count++;
        }
    } else if (type == 9) {
        unsigned child = number(1);
        t->count = number(4);
        for (unsigned i = 0; !bad && i < t->count; i++)
            parse(child, (Text){0}, depth + 1);
    } else if (type == 8)
        t->value = utf();
    else {
        unsigned n = type <= 6 ? 1 : number(4);
        if (n > sizeof snapshot)
            bad = 1;
        t->value = take(n * widths[type]);
    }
    t->next = ntags;
    return index;
}

static int root(unsigned n, int named) {
    cursor = snapshot;
    limit = cursor + n;
    ntags = 1;
    bad = 0;
    if (number(1) != 10)
        return 0;
    parse(10, named ? utf() : (Text){0}, 0);
    return !bad && cursor == limit;
}

#define CHILDREN(i, t) for (unsigned i = (t) + 1; i < tags[t].next; i = tags[i].next)
static unsigned find(unsigned parent, Text key) {
    CHILDREN(i, parent) if (equal(key, tags[i].name)) return i;
    return 0;
}
#define FIELD(t, s) find(t, (Text){TEXT(s)})

typedef struct {
    uint16_t n;
    uint8_t data[384];
} Name;
static int add(Name *name, Text text) {
    if (text.n > sizeof name->data - name->n)
        return 0;
    memcpy(name->data + name->n, text.p, text.n);
    name->n += text.n;
    return 1;
}

static int compare(Text a, Text b) {
    for (unsigned i = 0; i < a.n && i < b.n; i++)
        if (a.p[i] != b.p[i])
            return a.p[i] - b.p[i];
    return (int)a.n - (int)b.n;
}

// Mixed string and compound palettes wrap strings in a compound under the empty key.
static int state_name(unsigned t, Name *name) {
    name->n = 0;
    unsigned id = tags[t].type == 8 ? t : FIELD(t, "id");
    if (!id)
        id = FIELD(t, "");
    if (!id)
        id = FIELD(t, "Name");
    if (tags[id].type != 8 || !tags[id].value.n)
        return 0;
    Text block = tags[id].value;
    if (IS(block, "minecraft:air") || IS(block, "minecraft:cave_air") || IS(block, "minecraft:void_air"))
        return add(name, (Text){TEXT("AIR")});
    if (!add(name, block))
        return 0;
    unsigned props = FIELD(t, "properties");
    if (!props)
        props = FIELD(t, "Properties");
    if (!props || !tags[props].count)
        return 1;
    unsigned order[32], n = 0;
    CHILDREN(i, props) {
        if (n >= 32 || tags[i].type != 8)
            return 0;
        unsigned j = n++;
        while (j && compare(tags[order[j - 1]].name, tags[i].name) > 0) {
            order[j] = order[j - 1];
            j--;
        }
        order[j] = i;
    }
    if (!add(name, (Text){TEXT("_STATE_")}))
        return 0;
    for (unsigned i = 0; i < n; i++) {
        Tag *prop = &tags[order[i]];
        if (!add(name, (Text){TEXT("{")}) || !add(name, prop->name) || !add(name, (Text){TEXT(":")}) ||
            !add(name, prop->value) || !add(name, (Text){TEXT("}")}))
            return 0;
    }
    return 1;
}

typedef struct {
    unsigned size, quart;
    unsigned names[4096]; // Tags
    uint16_t cells[4096 + 64]; // Unset if the palette has one entry. unpack can write past 4096.
} Palette;
static Palette blocks, biomes;

static int unpack(Palette *p, unsigned t, unsigned min_bits) {
    unsigned list = FIELD(t, "palette");
    if (!list || !tags[list].count || tags[list].count > 4096)
        return 0;
    p->size = p->quart = 0;
    CHILDREN(i, list) p->names[p->size++] = i;
    if (p->size == 1)
        return 1;
    unsigned bits = min_bits;
    while ((1u << bits) < p->size)
        bits++;
    unsigned per = 64 / bits;
    uint64_t mask = (1u << bits) - 1;
    Text data = tags[FIELD(t, "data")].value;
    // Calcite writes per-block biomes. Older snapshots can still use a 4x4x4 grid.
    p->quart = p == &biomes && data.n == 8 * ((64 + per - 1) / per);
    unsigned cells = p->quart ? 64 : 4096;
    if (data.n != 8 * ((cells + per - 1) / per))
        return 0;
    for (unsigned i = 0; i < cells; i += per, data.p += 8) {
        uint64_t packed = __builtin_bswap64(word(data.p));
        // Four entries at a time. The next word overwrites what the last group writes too far.
        for (unsigned k = 0; k < per; k += 4, packed >>= 4 * bits) {
            uint64_t four = (packed & mask) | (packed >> bits & mask) << 16 |
                            (packed >> 2 * bits & mask) << 32 | (packed >> 3 * bits & mask) << 48;
            memcpy(&p->cells[i + k], &four, 8);
        }
    }
    if (p->quart) {
        // Widen the first layer of each group of four, then repeat it.
        uint16_t grid[64];
        memcpy(grid, p->cells, sizeof grid);
        for (unsigned i = 0; i < 4096; i += 1024) {
            for (unsigned k = 0; k < 256; k += 4) {
                uint64_t four = grid[i / 64 | (k >> 4 & 12) | (k >> 2 & 3)] * 0x0001000100010001ull;
                memcpy(&p->cells[i + k], &four, 8);
            }
            for (unsigned k = 256; k < 1024; k += 256)
                memcpy(p->cells + i + k, p->cells + i, 512);
        }
    }
    return 1;
}

// Minecraft 26.4 texture tint colors, in dye order.
static unsigned glass_color(Name *name) {
    static const Text dyes[] = {
        (Text){TEXT("white")},      (Text){TEXT("orange")}, (Text){TEXT("magenta")},
        (Text){TEXT("light_blue")}, (Text){TEXT("yellow")}, (Text){TEXT("lime")},
        (Text){TEXT("pink")},       (Text){TEXT("gray")},   (Text){TEXT("light_gray")},
        (Text){TEXT("cyan")},       (Text){TEXT("purple")}, (Text){TEXT("blue")},
        (Text){TEXT("brown")},      (Text){TEXT("green")},  (Text){TEXT("red")},
        (Text){TEXT("black")}};
    static const uint32_t colors[] = {0xfff9fffe, 0xfff9801d, 0xffc74ebd, 0xff3ab3da, 0xfffed83d, 0xff80c71f,
                                      0xfff38baa, 0xff474f52, 0xff9d9d97, 0xff169c9c, 0xff8932b8, 0xff3c44aa,
                                      0xff835432, 0xff5e7c16, 0xffb02e26, 0xff1d1d21};
    Text id = {name->data, name->n};
    if (id.n < 10 || !IS(((Text){id.p, 10}), "minecraft:"))
        return 0;
    id.p += 10;
    id.n -= 10;
    for (unsigned i = 0; i < id.n; i++)
        if (id.p[i] == '_' && i + 7 <= id.n && IS(((Text){id.p + i, 7}), "_STATE_")) {
            id.n = i;
            break;
        }
    for (unsigned i = 0; i < 16; i++) {
        unsigned n = dyes[i].n;
        if (id.n <= n || !equal(dyes[i], (Text){id.p, n}))
            continue;
        Text suffix = {id.p + n, id.n - n};
        if (IS(suffix, "_stained_glass") || IS(suffix, "_stained_glass_pane"))
            return colors[i];
    }
    return 0;
}

static uint32_t dyes_by_id[4096];
static uint8_t air_by_id[4096];
static Name mapping[4096];
static uint16_t slots[8192];
static unsigned count;
static int intern(Name *biome, Name *block) {
    Name key;
    key.n = 0;
    if (!add(&key, (Text){biome->data, biome->n}) || !add(&key, (Text){TEXT("_DH-BSW_")}) ||
        !add(&key, (Text){block->data, block->n}))
        return -1;
    memset(key.data + key.n, 0, 7 < sizeof key.data - key.n ? 7 : sizeof key.data - key.n);
    uint64_t hash = 0;
    for (unsigned i = 0; i < key.n; i += 8)
        hash = (hash ^ word(key.data + i)) * 0x9e3779b97f4a7c15ull;
    unsigned slot = hash >> 51;
    while (slots[slot]) {
        unsigned id = slots[slot] - 1;
        if (equal((Text){mapping[id].data, mapping[id].n}, (Text){key.data, key.n}))
            return id;
        slot = (slot + 1) % 8192;
    }
    if (count == 4096)
        return -1;
    slots[slot] = count + 1;
    dyes_by_id[count] = glass_color(block);
    mapping[count].n = key.n;
    memcpy(mapping[count].data, key.data, key.n);
    air_by_id[count] = IS(((Text){block->data, block->n}), "AIR");
    return count++;
}

typedef struct {
    uint16_t id, height, bottom;
    uint8_t light;
} Run;
typedef struct {
    unsigned n;
    Run runs[512];
} Column;
static Column columns[4096];
static unsigned sections[256];
static int floor_y, layer;
// Light by layer, lowest first. Two layers of the slice above follow its 16.
static uint8_t light[18 * 256];
static uint16_t lowest[256]; // Material at the bottom of the slice above
typedef struct {
    int32_t x, y, z;
    uint32_t color;
} Beam;
typedef struct {
    unsigned n;
    Beam items[128];
} Beams;
static Beams beams;

static void collect_beacons(int cx, int cz) {
    unsigned list = FIELD(1, "block_entities");
    CHILDREN(i, list) {
        if (beams.n == 128)
            return;
        if (!IS(tags[FIELD(i, "id")].value, "minecraft:beacon"))
            continue;
        Text levels = tags[FIELD(i, "Levels")].value;
        if (levels.n != 4 || !read_be(levels.p, 4))
            continue;
        Text x = tags[FIELD(i, "x")].value, y = tags[FIELD(i, "y")].value, z = tags[FIELD(i, "z")].value;
        if (x.n != 4 || y.n != 4 || z.n != 4)
            continue;
        Beam b = {(int32_t)read_be(x.p, 4), (int32_t)read_be(y.p, 4), (int32_t)read_be(z.p, 4), 0xffffffff};
        if ((b.x >> 4) == cx && (b.z >> 4) == cz)
            beams.items[beams.n++] = b;
    }
}

static int prepare(unsigned n, int sky) {
    if (!root(n, 1))
        return 0;
    unsigned list = FIELD(1, "sections"), y = FIELD(1, "yPos");
    if (!list || tags[y].type != 3)
        return 0;
    floor_y = (int)read_be(tags[y].value.p, 4);
    if (floor_y < -128 || floor_y > 127)
        return 0;
    layer = -1;
    int light_layer = -1;
    Text cap = {0};
    for (int i = 0; i < 256; i++) {
        sections[i] = 0;
        light[4096 + i] = sky ? 15 : 0;
        lowest[i] = 0xffff;
    }
    CHILDREN(i, list) {
        unsigned sy = FIELD(i, "Y");
        if (tags[sy].type != 1)
            continue;
        int idx = (int8_t)*tags[sy].value.p - floor_y;
        if (!FIELD(i, "block_states")) {
            Text data = tags[FIELD(i, "SkyLight")].value;
            if (idx > light_layer && data.n == 2048) {
                light_layer = idx;
                cap = data;
            }
            continue;
        }
        if (idx < 0 || idx >= 255)
            return 0;
        sections[idx] = i;
        if (idx > layer)
            layer = idx;
    }
    if (light_layer == layer + 1 && cap.n)
        for (unsigned i = 0; i < 256; i++)
            light[4096 + i] = (cap.p[i / 2] >> ((i & 1) * 4)) & 15;
    return layer >= 0;
}

static int surface_only;
static uint8_t covered[256];
static unsigned uncovered;

static int uniform_light(Text data) {
    if (!data.n)
        return 1;
    if (data.n != 2048 || (data.p[0] & 15) != data.p[0] >> 4)
        return 0;
    uint64_t expected = 0x0101010101010101ull * data.p[0];
    for (unsigned i = 0; i < 2048; i += 8) {
        uint64_t value;
        memcpy(&value, data.p + i, 8);
        if (value != expected)
            return 0;
    }
    return 1;
}

static uint64_t nibbles(const uint8_t *p) {
    uint32_t packed;
    memcpy(&packed, p, 4);
    uint64_t v = packed;
    v = (v | v << 16) & 0x0000ffff0000ffffull;
    v = (v | v << 8) & 0x00ff00ff00ff00ffull;
    return (v | v << 4) & 0x0f0f0f0f0f0f0f0full;
}

// Both light arrays, block light in the high bits. Missing skylight carries down from above.
static int unpack_light(Text sky, Text block) {
    int same = uniform_light(sky) && uniform_light(block);
    if (same && sky.n) {
        memset(light, (sky.p[0] & 15) | (block.n ? block.p[0] & 0xf0 : 0), 4096);
        return 1;
    }
    for (unsigned i = 0; i < 4096; i += 8) {
        uint64_t v = sky.n == 2048 ? nibbles(sky.p + i / 2)
                                   : word(light + 4096 + i % 256) & 0x0f0f0f0f0f0f0f0full;
        if (block.n == 2048)
            v |= nibbles(block.p + i / 2) << 4;
        memcpy(light + i, &v, 8);
    }
    return same;
}

static uint32_t pairs[512];
static uint16_t ids[512];
static unsigned chunk_columns; // Of the chunk being read, in the section
static unsigned emitted, named, compared; // Of the slice being read, for its cost

static int material(unsigned cell) {
    unsigned b = blocks.size == 1 ? 0 : blocks.cells[cell], m = biomes.size == 1 ? 0 : biomes.cells[cell];
    if (b >= blocks.size || m >= biomes.size)
        return -1;
    unsigned key = m * 4096 + b, slot = (m * 31 + b) % 512;
    if (!ids[slot] || pairs[slot] != key) {
        static Name biome, block;
        if (!state_name(biomes.names[m], &biome) || !state_name(blocks.names[b], &block))
            return -1;
        int id = intern(&biome, &block);
        if (id < 0)
            return -1;
        pairs[slot] = key;
        ids[slot] = id + 1;
        named++;
    }
    return ids[slot] - 1;
}

// Start a run if the block differs from the one above. close_runs fills in the heights.
static int emit(unsigned y, unsigned a) {
    if (surface_only && covered[a])
        return 1;
    emitted++;
    int id = material(y * 256 + a);
    if (id < 0)
        return 0;
    // A face is lit by the block above it.
    unsigned lit = light[(y + 1) * 256 + a];
    Column *c = &columns[chunk_columns + (a & 15) * 64 + a / 16];
    Run *last = c->n ? &c->runs[c->n - 1] : 0;
    lowest[a] = id;
    if (last && last->id == id && last->light == lit)
        return 1;
    if (c->n == 512)
        return 0;
    c->runs[c->n++] = (Run){.id = id, .height = layer * 16 + y + 1, .light = lit};
    // Blocks below the surface must not reach the palette.
    if (surface_only && !air_by_id[id]) {
        covered[a] = 1;
        uncovered--;
    }
    return 1;
}

static void close_runs(void) {
    for (unsigned a = 0; a < 256; a++) {
        Column *c = &columns[chunk_columns + (a & 15) * 64 + a / 16];
        unsigned bottom = 0;
        for (unsigned k = c->n; k--;) {
            unsigned top = c->runs[k].height;
            c->runs[k].bottom = bottom;
            c->runs[k].height = top - bottom;
            bottom = top;
        }
    }
}

// Returns the approximate cost in thousands of WASM instructions, or 0 for invalid data.
static unsigned slice(unsigned chunk) {
    unsigned t = sections[layer];
    if (!t)
        return 0;
    chunk_columns = chunk / 4 * 16 * 64 + chunk % 4 * 16;
    if (!unpack(&blocks, FIELD(t, "block_states"), 4) || !unpack(&biomes, FIELD(t, "biomes"), 1))
        return 0;
    int single = blocks.size == 1 && biomes.size == 1;
    int same_light = unpack_light(tags[FIELD(t, "SkyLight")].value, tags[FIELD(t, "BlockLight")].value);
    memset(ids, 0, sizeof ids);
    emitted = named = compared = 0;

    // Palettes differ between slices, so compare the top layer by material.
    for (unsigned a = 0; a < 256; a += 4) {
        const uint16_t *b = blocks.cells + 3840 + a, *m = biomes.cells + 3840 + a;
        uint32_t lit, before;
        memcpy(&lit, light + 4096 + a, 4);
        memcpy(&before, light + 4352 + a, 4);
        if (lit == before && (blocks.size == 1 || word(b) == b[0] * 0x0001000100010001ull) &&
            (biomes.size == 1 || word(m) == m[0] * 0x0001000100010001ull)) {
            if (surface_only && covered[a] && covered[a + 1] && covered[a + 2] && covered[a + 3])
                continue;
            // A group with a covered column goes through emit, so its block stays out of the palette.
            if (!surface_only || !(covered[a] | covered[a + 1] | covered[a + 2] | covered[a + 3])) {
                int id = material(3840 + a);
                if (id < 0)
                    return 0;
                if (word(&lowest[a]) == id * 0x0001000100010001ull)
                    continue;
            }
        }
        for (unsigned k = a; k < a + 4; k++)
            if (!emit(15, k))
                return 0;
    }

    // Below that, only cells that differ from the cell above can start a run.
    unsigned stop = single && same_light ? 14 : 0;
    int coarse = blocks.size == 1 && same_light && biomes.quart;
    for (unsigned y = 15; y-- > stop && (!surface_only || uncovered);) {
        if (coarse && y != 14 && y % 4 != 3)
            continue;
        compared++;
        const uint8_t *lit = light + (y + 1) * 256;
        const uint16_t *b = blocks.cells + y * 256, *m = biomes.cells + y * 256;
        for (unsigned a = 0; a < 256; a += 4) {
            uint32_t now, before;
            memcpy(&now, lit + a, 4);
            memcpy(&before, lit + 256 + a, 4);
            uint64_t changed = now ^ before;
            if (blocks.size > 1)
                changed |= word(b + a) ^ word(b + 256 + a);
            if (biomes.size > 1)
                changed |= word(m + a) ^ word(m + 256 + a);
            if (!changed)
                continue;
            for (unsigned k = a; k < a + 4; k++)
                if ((lit[k] != lit[k + 256] || (blocks.size > 1 && b[k] != b[k + 256]) ||
                     (biomes.size > 1 && m[k] != m[k + 256])) && !emit(y, k))
                    return 0;
        }
    }

    // Fitted to the fuel wasmtime counts on generated terrain, rounded up.
    unsigned cost = 25 + emitted / 4 + named * 4 + compared * 6 + (same_light ? 0 : 15) +
                    (blocks.size > 1 ? 105 : 0) + (biomes.size > 1 && !biomes.quart ? 80 : 0);

    // Nothing below the surface is sent once every column has reached it.
    if (!layer || (surface_only && !uncovered)) {
        layer = -1;
        close_runs();
        cost += surface_only ? 70 : 185;
    } else {
        layer--;
        memcpy(light + 4352, light + 256, 256);
        memcpy(light + 4096, light, 256);
    }
    return cost;
}

static void tint(unsigned chunk, unsigned first) {
    for (unsigned b = first; b < beams.n; b++) {
        Beam *beam = &beams.items[b];
        Column *c = &columns[(chunk / 4 * 16 + (beam->x & 15)) * 64 + chunk % 4 * 16 + (beam->z & 15)];
        int colored = 0;
        for (unsigned k = c->n; k; k--) {
            Run r = c->runs[k - 1];
            if (floor_y * 16 + r.bottom <= beam->y)
                continue;
            unsigned dye = dyes_by_id[r.id];
            if (!dye)
                continue;
            if (!colored)
                beam->color = dye;
            else
                for (unsigned y = 0; y < r.height && dye != beam->color; y++)
                    beam->color = (beam->color & dye) + (((beam->color ^ dye) & 0xfefefefeu) >> 1);
            colored = 1;
        }
    }
}
