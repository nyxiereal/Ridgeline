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

static uint64_t load(const void *p) {
    uint64_t v;
    memcpy(&v, p, 8);
    return v;
}

static int equal(Text a, Text b) {
    if (a.n != b.n)
        return 0;
    if (a.n < 8) {
        for (unsigned i = 0; i < a.n; i++)
            if (a.p[i] != b.p[i])
                return 0;
        return 1;
    }
    // The tail differs most often, because names share a namespace. Check it first.
    if (load(a.p + a.n - 8) != load(b.p + a.n - 8))
        return 0;
    for (unsigned i = 0; i + 8 < a.n; i += 8)
        if (load(a.p + i) != load(b.p + i))
            return 0;
    return 1;
}

static unsigned digest(Text t) {
    uint64_t hash = t.n;
    for (; t.n >= 8; t.p += 8, t.n -= 8)
        hash = (hash ^ load(t.p)) * 0x9e3779b97f4a7c15u, hash ^= hash >> 32;
    for (; t.n; t.p++, t.n--)
        hash = (hash ^ *t.p) * 0x9e3779b97f4a7c15u, hash ^= hash >> 32;
    return hash;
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

static int root(const uint8_t *data, unsigned n, int named) {
    cursor = data;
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
// Returns the number of properties, sorted by name into `order`, or -1 for a malformed entry.
static int state_parts(unsigned t, Text *block, unsigned order[32]) {
    unsigned id = tags[t].type == 8 ? t : FIELD(t, "id");
    if (!id)
        id = FIELD(t, "");
    if (!id)
        id = FIELD(t, "Name");
    if (tags[id].type != 8 || !tags[id].value.n)
        return -1;
    *block = tags[id].value;
    unsigned props = FIELD(t, "properties");
    if (!props)
        props = FIELD(t, "Properties");
    if (!props)
        return 0;
    unsigned n = 0;
    CHILDREN(i, props) {
        if (n >= 32 || tags[i].type != 8)
            return -1;
        unsigned j = n++;
        while (j && compare(tags[order[j - 1]].name, tags[i].name) > 0) {
            order[j] = order[j - 1];
            j--;
        }
        order[j] = i;
    }
    return n;
}

static int is_air(Text block) {
    return IS(block, "minecraft:air") || IS(block, "minecraft:cave_air") || IS(block, "minecraft:void_air");
}

// Distant Horizons writes minecraft:oak_log_STATE_{axis:x}.
static int state_name(unsigned t, Name *name) {
    Text block;
    unsigned order[32];
    name->n = 0;
    int n = state_parts(t, &block, order);
    if (n < 0)
        return 0;
    if (is_air(block))
        return add(name, (Text){TEXT("AIR")});
    if (!add(name, block))
        return 0;
    if (!n)
        return 1;
    if (!add(name, (Text){TEXT("_STATE_")}))
        return 0;
    for (int i = 0; i < n; i++) {
        Tag *prop = &tags[order[i]];
        if (!add(name, (Text){TEXT("{")}) || !add(name, prop->name) || !add(name, (Text){TEXT(":")}) ||
            !add(name, prop->value) || !add(name, (Text){TEXT("}")}))
            return 0;
    }
    return 1;
}

typedef struct {
    unsigned size;
    uint16_t index[4096];
    Name names[4096];
} Palette;
static Palette blocks, biomes;

// Inlined for each common width, which halves the number of instructions per cell.
static inline __attribute__((always_inline)) void spread(uint16_t *out, const uint8_t *in, unsigned n, unsigned bits) {
    unsigned per = 64 / bits, mask = (1u << bits) - 1, i = 0;
    for (; i + per <= n; i += per, in += 8) {
        uint64_t word = __builtin_bswap64(load(in));
        for (unsigned k = 0; k < per; k++)
            out[i + k] = word >> (k * bits) & mask;
    }
    if (i < n)
        for (uint64_t word = __builtin_bswap64(load(in)); i < n; i++, word >>= bits)
            out[i] = word & mask;
}

static int unpack(Palette *p, unsigned t, unsigned min_bits) {
    unsigned list = FIELD(t, "palette");
    if (!list || !tags[list].count || tags[list].count > 4096)
        return 0;
    p->size = 0;
    CHILDREN(i, list) if (!state_name(i, &p->names[p->size++])) return 0;
    if (p->size == 1) {
        memset(p->index, 0, sizeof p->index);
        return 1;
    }
    unsigned bits = min_bits;
    while ((1u << bits) < p->size)
        bits++;
    unsigned per = 64 / bits;
    Text data = tags[FIELD(t, "data")].value;
    // Calcite writes per-block biomes. Older snapshots can still use a 4x4x4 grid.
    int quart = p == &biomes && data.n == 8 * ((64 + per - 1) / per);
    unsigned n = quart ? 64 : 4096;
    if (data.n != 8 * ((n + per - 1) / per))
        return 0;
    switch (bits) {
    case 4:
        spread(p->index, data.p, n, 4);
        break;
    case 5:
        spread(p->index, data.p, n, 5);
        break;
    case 6:
        spread(p->index, data.p, n, 6);
        break;
    case 7:
        spread(p->index, data.p, n, 7);
        break;
    default:
        spread(p->index, data.p, n, bits);
    }
    // Walk backwards so that no cell is read after it was overwritten.
    for (int i = 4095; quart && i >= 0; i--)
        p->index[i] = p->index[((i >> 6) & 48) | ((i >> 4) & 12) | ((i >> 2) & 3)];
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
static Name mapping[4096];
static uint16_t slots[8192];
static unsigned count;
static int intern(Name *biome, Name *block) {
    Name key;
    key.n = 0;
    if (!add(&key, (Text){biome->data, biome->n}) || !add(&key, (Text){TEXT("_DH-BSW_")}) ||
        !add(&key, (Text){block->data, block->n}))
        return -1;
    unsigned slot = digest((Text){key.data, key.n}) % 8192;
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
    for (unsigned i = 0; i < key.n; i++)
        mapping[count].data[i] = key.data[i];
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
// Light of the section being sampled, in 16 layers of 128 bytes, and of the layer above it.
static uint8_t lamps[17 * 128], days[17 * 128];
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
    if (!root(snapshot, n, 1))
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
    memset(sections, 0, sizeof sections);
    memset(lamps + 2048, 0, 128);
    memset(days + 2048, sky ? 255 : 0, 128);
    CHILDREN(i, list) {
        unsigned sy = FIELD(i, "Y");
        if (tags[sy].type != 1)
            continue;
        int idx = (int8_t)*tags[sy].value.p - floor_y;
        if (!FIELD(i, "block_states")) {
            Text light = tags[FIELD(i, "SkyLight")].value;
            if (idx > light_layer && light.n == 2048) {
                light_layer = idx;
                cap = light;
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
        memcpy(days + 2048, cap.p, 128);
    return layer >= 0;
}

static int surface_only;
static uint8_t covered[256];
static unsigned open, slice_cost;

// Whether 16 cells hold the same values as the 16 above them.
static int same_row(const uint16_t *p) {
    return !((load(p) ^ load(p + 256)) | (load(p + 4) ^ load(p + 260)) | (load(p + 8) ^ load(p + 264)) |
             (load(p + 12) ^ load(p + 268)));
}

// Adds the runs of one section, from the top layer to the bottom one. A block is lit by the cell
// above it. The last run of each column stays open, with its top in `bottom`, until a change.
static int slice(unsigned chunk) {
    unsigned t = sections[layer];
    if (!t || !unpack(&blocks, FIELD(t, "block_states"), 4) || !unpack(&biomes, FIELD(t, "biomes"), 1))
        return 0;
    Text sky = tags[FIELD(t, "SkyLight")].value, light = tags[FIELD(t, "BlockLight")].value;
    if (light.n == 2048)
        memcpy(lamps, light.p, 2048);
    else
        memset(lamps, 0, 2048);
    if (sky.n == 2048)
        memcpy(days, sky.p, 2048);
    else // Without saved skylight, the layer above carries down.
        for (unsigned y = 0; y < 16; y++)
            memcpy(days + y * 128, days + 2048, 128);
    // Instructions, fitted to generated terrain. One section can cost 1.5 times its estimate.
    slice_cost = 45000 + (blocks.size > 1 ? 70000 : 0) + (biomes.size > 1 ? 70000 : 0) + (blocks.size > 16 ? 100000 : 0);
    static uint32_t pairs[512];
    static uint16_t ids[512];
    memset(ids, 0, sizeof ids);
    unsigned key = UINT32_MAX, id = 0, solid = 0;
    for (int y = 15; y >= 0; y--)
        for (unsigned z = 0; z < 16; z++) {
            unsigned row = y * 256 + z * 16, lit = (y + 1) * 128 + z * 8;
            if (y < 15 && (blocks.size == 1 || same_row(blocks.index + row)) &&
                (biomes.size == 1 || same_row(biomes.index + row)) && load(lamps + lit) == load(lamps + lit + 128) &&
                load(days + lit) == load(days + lit + 128))
                continue;
            slice_cost += 1500;
            for (unsigned x = 0; x < 16; x++) {
                unsigned shift = (x & 1) * 4, at = lit + x / 2;
                if ((surface_only && covered[z * 16 + x]) ||
                    (y < 15 && blocks.index[row + x] == blocks.index[row + x + 256] &&
                     (biomes.size == 1 || biomes.index[row + x] == biomes.index[row + x + 256]) &&
                     !(((lamps[at] ^ lamps[at + 128]) | (days[at] ^ days[at + 128])) >> shift & 15)))
                    continue;
                unsigned b = blocks.index[row + x], m = biomes.index[row + x], pair = m * 4096 + b;
                if (pair != key) {
                    unsigned slot = (m * 31 + b) % 512;
                    if (!ids[slot] || pairs[slot] != pair) {
                        int found = b < blocks.size && m < biomes.size ? intern(&biomes.names[m], &blocks.names[b]) : -1;
                        if (found < 0)
                            return 0;
                        pairs[slot] = pair;
                        ids[slot] = found + 1;
                    }
                    key = pair;
                    id = ids[slot] - 1;
                    solid = !IS(((Text){blocks.names[b].data, blocks.names[b].n}), "AIR");
                }
                unsigned top = layer * 16 + y + 1;
                unsigned illumination = (lamps[at] >> shift & 15) << 4 | (days[at] >> shift & 15);
                Column *c = &columns[(chunk / 4 * 16 + x) * 64 + chunk % 4 * 16 + z];
                Run *last = c->n ? &c->runs[c->n - 1] : 0;
                if (last) {
                    if (last->id == id && last->light == illumination)
                        continue;
                    if (c->n == 512)
                        return 0;
                    last->height = last->bottom - top;
                    last->bottom = top;
                }
                c->runs[c->n++] = (Run){id, 0, top, illumination};
                slice_cost += 120;
                if (surface_only && solid) {
                    c->runs[c->n - 1] = (Run){id, top, 0, illumination};
                    covered[z * 16 + x] = 1;
                    open--;
                }
            }
        }
    memcpy(lamps + 2048, lamps, 128);
    memcpy(days + 2048, days, 128);
    if (surface_only && !open)
        layer = 0; // Nothing below shows.
    if (layer--)
        return 1;
    for (unsigned i = 0; i < 256; i++) {
        Column *c = &columns[(chunk / 4 * 16 + i / 16) * 64 + chunk % 4 * 16 + i % 16];
        Run *last = &c->runs[c->n - 1];
        if (!last->height) {
            last->height = last->bottom;
            last->bottom = 0;
        }
    }
    return 1;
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
