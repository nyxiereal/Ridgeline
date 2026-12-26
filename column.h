// Encode one chunk as an LSS protocol 20 column, the format that feeds Voxy.
// Block data keeps the packed longs of the snapshot. Biomes are sampled once per 4x4x4 cell.
#define COLUMN_LIMIT 1000000u
#define DICTIONARY 8192u
static Tag column_tags[65536];
static uint8_t column_snapshot[4194304], column_body[COLUMN_LIMIT], section_bytes[COLUMN_LIMIT],
    dictionary_bytes[262144];
static struct {
    uint32_t at;
    uint16_t len;
} dictionary[DICTIONARY / 2];
static uint16_t dictionary_slots[DICTIONARY];
static unsigned dictionary_n, dictionary_end;

typedef struct {
    uint8_t *p;
    unsigned n, cap;
} Out;

static void out_bytes(Out *o, const uint8_t *p, unsigned n) {
    // A cap of zero marks an overflow and rejects everything after it.
    if (n > o->cap - o->n) {
        o->cap = o->n = 0;
        return;
    }
    memcpy(o->p + o->n, p, n);
    o->n += n;
}

static void out_byte(Out *o, unsigned value) {
    uint8_t b = value;
    out_bytes(o, &b, 1);
}

static void out_varint(Out *o, unsigned value) {
    for (; value >= 128; value >>= 7)
        out_byte(o, value | 128);
    out_byte(o, value);
}

static void out_long(Out *o, uint64_t value) {
    value = __builtin_bswap64(value);
    out_bytes(o, (uint8_t *)&value, 8);
}

// Returns the index of a name in the column's dictionary, or -1 when it is full.
static int word(Name *name) {
    unsigned hash = 2166136261u;
    for (unsigned i = 0; i < name->n; i++)
        hash = (hash ^ name->data[i]) * 16777619u;
    unsigned slot = hash % DICTIONARY;
    for (; dictionary_slots[slot]; slot = (slot + 1) % DICTIONARY) {
        unsigned id = dictionary_slots[slot] - 1;
        if (equal((Text){dictionary_bytes + dictionary[id].at, dictionary[id].len},
                  (Text){name->data, name->n}))
            return id;
    }
    if (dictionary_n == DICTIONARY / 2 || dictionary_end + name->n > sizeof dictionary_bytes)
        return -1;
    memcpy(dictionary_bytes + dictionary_end, name->data, name->n);
    dictionary[dictionary_n].at = dictionary_end;
    dictionary[dictionary_n].len = name->n;
    dictionary_end += name->n;
    dictionary_slots[slot] = ++dictionary_n;
    return dictionary_n - 1;
}

enum { SOLID = 1, FLUID = 1 << 16 };

// The counts match nonEmptyBlockCount and fluidCount of a Minecraft section.
static unsigned state_flags(Text block, const unsigned *order, int n) {
    if (is_air(block))
        return 0;
    static const Text wet[] = {{TEXT("minecraft:water")}, {TEXT("minecraft:lava")},
                               {TEXT("minecraft:bubble_column")}, {TEXT("minecraft:kelp")},
                               {TEXT("minecraft:kelp_plant")}, {TEXT("minecraft:seagrass")},
                               {TEXT("minecraft:tall_seagrass")}};
    for (unsigned i = 0; i < sizeof wet / sizeof *wet; i++)
        if (equal(block, wet[i]))
            return SOLID | FLUID;
    for (int i = 0; i < n; i++)
        if (IS(tags[order[i]].name, "waterlogged") && IS(tags[order[i]].value, "true"))
            return SOLID | FLUID;
    return SOLID;
}

// The identity format is minecraft:oak_log[axis=x], with the names in ascending order.
static int identity(unsigned t, Name *name, unsigned *flags) {
    Text block;
    unsigned order[32];
    name->n = 0;
    int n = state_parts(t, &block, order);
    if (n < 0 || !add(name, block))
        return 0;
    *flags = state_flags(block, order, n);
    for (int i = 0; i < n; i++)
        if (!add(name, i ? (Text){TEXT(",")} : (Text){TEXT("[")}) || !add(name, tags[order[i]].name) ||
            !add(name, (Text){TEXT("=")}) || !add(name, tags[order[i]].value))
            return 0;
    return !n || add(name, (Text){TEXT("]")});
}

typedef struct {
    unsigned size, bits, per;
    Text data;
    uint16_t words[4096];
    uint32_t flags[4096];
} States;
static States states, climate;

static unsigned width(unsigned size, unsigned bits) {
    while ((1u << bits) < size)
        bits++;
    return bits;
}

// Reads a paletted container without unpacking it. Returns the number of entries per axis, or 0.
static unsigned container(States *s, unsigned t, unsigned min_bits) {
    static Name name;
    unsigned list = FIELD(t, "palette");
    if (!list || !tags[list].count || tags[list].count > 4096)
        return 0;
    s->size = 0;
    CHILDREN(i, list) {
        if (!identity(i, &name, &s->flags[s->size]))
            return 0;
        int id = word(&name);
        if (id < 0)
            return 0;
        s->words[s->size++] = id;
    }
    s->bits = 0;
    if (s->size == 1)
        return 16;
    s->bits = width(s->size, min_bits);
    s->per = 64 / s->bits;
    s->data = tags[FIELD(t, "data")].value;
    if (s->data.n == 8 * ((4096 + s->per - 1) / s->per))
        return 16;
    return min_bits == 1 && s->data.n == 8 * ((64 + s->per - 1) / s->per) ? 4 : 0;
}

static unsigned entry(States *s, unsigned i) {
    if (!s->bits)
        return 0;
    uint64_t v;
    memcpy(&v, s->data.p + i / s->per * 8, 8);
    unsigned k = (__builtin_bswap64(v) >> (i % s->per * s->bits)) & ((1u << s->bits) - 1);
    return k < s->size ? k : 0;
}

static unsigned tally(States *s) {
    unsigned any = 0, all = SOLID | FLUID;
    for (unsigned i = 0; i < s->size; i++) {
        any |= s->flags[i];
        all &= s->flags[i];
    }
    if (any == all)
        return any * 4096;
    unsigned total = 0, mask = (1u << s->bits) - 1;
    for (unsigned i = 0, k = 0; i < 4096; k += 8) {
        uint64_t v;
        memcpy(&v, s->data.p + k, 8);
        v = __builtin_bswap64(v);
        for (unsigned j = 0; j < s->per && i < 4096; j++, i++, v >>= s->bits)
            total += s->flags[v & mask];
    }
    return total;
}

// Packs small arrays of dictionary words into a container with its own palette.
static void out_packed(Out *o, const uint16_t *values, unsigned n, unsigned min_bits) {
    static uint16_t local[DICTIONARY / 2], used[4096], index[4096];
    unsigned size = 0;
    for (unsigned i = 0; i < n; i++) {
        unsigned v = values[i], k = local[v];
        if (k >= size || used[k] != v) {
            k = local[v] = size;
            used[size++] = v;
        }
        index[i] = k;
    }
    unsigned bits = size == 1 ? 0 : width(size, min_bits);
    out_byte(o, bits);
    if (!bits) {
        out_varint(o, used[0]);
        return;
    }
    out_varint(o, size);
    for (unsigned i = 0; i < size; i++)
        out_varint(o, used[i]);
    unsigned per = 64 / bits;
    for (unsigned i = 0; i < n;) {
        uint64_t v = 0;
        for (unsigned j = 0; j < per && i < n; j++)
            v |= (uint64_t)index[i++] << (j * bits);
        out_long(o, v);
    }
}

static int lit(Text light) {
    if (light.n != 2048)
        return 0;
    for (unsigned i = 0; i < 2048; i += 8) {
        uint64_t v;
        memcpy(&v, light.p + i, 8);
        if (v)
            return 1;
    }
    return 0;
}

static void out_light(Out *o, Text light, const uint8_t *hidden) {
    static uint8_t shown[2048];
    if (hidden && lit(light)) {
        for (unsigned i = 0; i < 4096; i += 2)
            shown[i / 2] = light.p[i / 2] & ((hidden[i] ? 0 : 15) | (hidden[i + 1] ? 0 : 240));
        light.p = shown;
    }
    int on = lit(light);
    out_byte(o, on);
    if (on)
        out_bytes(o, light.p, 2048);
}

// Encodes the chunk held in `tags`. Returns the body length, or 0 for an unusable snapshot.
// `surface` hides everything below the first block of each column, as the DH encoder does.
static unsigned encode_column(int surface) {
    static uint8_t hidden[4096];
    static uint16_t cells[4096], top[256], sky_biome[16];
    static uint8_t covered_at[256];
    unsigned list = FIELD(1, "sections"), at[256] = {0}, solid[256] = {0};
    if (!list)
        return 0;
    dictionary_n = dictionary_end = 0;
    memset(dictionary_slots, 0, sizeof dictionary_slots);
    int low = 256, high = -1;
    CHILDREN(i, list) {
        unsigned y = FIELD(i, "Y");
        if (tags[y].type != 1)
            continue;
        unsigned k = (uint8_t)(*tags[y].value.p + 128);
        at[k] = i;
        unsigned t = FIELD(i, "block_states");
        if (!t)
            continue;
        if (container(&states, t, 4) != 16)
            return 0;
        solid[k] = tally(&states);
        if (solid[k]) {
            if ((int)k < low)
                low = k;
            if ((int)k > high)
                high = k;
        }
    }
    // Only sections that are sent may fill the dictionary.
    dictionary_n = dictionary_end = 0;
    memset(dictionary_slots, 0, sizeof dictionary_slots);
    memset(covered_at, 0, sizeof covered_at);
    Out o = {section_bytes, 0, sizeof section_bytes};
    unsigned count = 0;
    int buried = 0;
    for (int k = 255; k >= 0; k--) {
        unsigned t = at[k];
        if (!t)
            continue;
        Text light = tags[FIELD(t, "BlockLight")].value, sky = tags[FIELD(t, "SkyLight")].value;
        // Lit air next to the terrain lights its outer faces. LSS drops the rest of the sky.
        int edge = high >= 0 && k >= low - 1 && k <= high + 1 && lit(sky);
        if (!solid[k] && !edge && !(surface ? buried : lit(light)))
            continue;
        buried |= solid[k] != 0;
        unsigned blocks_tag = FIELD(t, "block_states"), biomes_tag = FIELD(t, "biomes");
        static Name air = {13, "minecraft:air"}, plains = {16, "minecraft:plains"};
        if (blocks_tag) {
            if (container(&states, blocks_tag, 4) != 16)
                return 0;
        } else {
            int id = word(&air);
            if (id < 0)
                return 0;
            states.size = 1;
            states.bits = states.flags[0] = 0;
            states.words[0] = id;
        }
        unsigned total = solid[k];
        Out header = o;
        out_byte(&o, k - 128);
        out_bytes(&o, (const uint8_t[4]){0}, 4);
        if (surface) {
            total = 0;
            for (int i = 4095; i >= 0; i--) {
                unsigned a = i & 255, e = entry(&states, i);
                hidden[i] = covered_at[a];
                if (!covered_at[a] && states.flags[e]) {
                    covered_at[a] = 1 + (states.flags[e] >= FLUID);
                    top[a] = states.words[e];
                }
                cells[i] = covered_at[a] ? top[a] : states.words[e];
                total += covered_at[a] == 2 ? SOLID | FLUID : covered_at[a];
            }
            out_packed(&o, cells, 4096, 4);
        } else {
            out_byte(&o, states.bits);
            if (states.bits)
                out_varint(&o, states.size);
            for (unsigned i = 0; i < states.size; i++)
                out_varint(&o, states.words[i]);
            if (states.bits)
                out_bytes(&o, states.data.p, states.data.n);
        }
        if (header.cap && o.cap) {
            uint8_t counts[4] = {total >> 8 & 255, total & 255, total >> 24, total >> 16 & 255};
            memcpy(o.p + header.n + 1, counts, 4);
        }
        unsigned grid = 16;
        if (biomes_tag) {
            grid = container(&climate, biomes_tag, 1);
            if (!grid)
                return 0;
        } else {
            int id = word(&plains);
            if (id < 0)
                return 0;
            climate.size = 1;
            climate.bits = 0;
            climate.words[0] = id;
        }
        uint16_t quarts[64];
        for (int i = 63; i >= 0; i--) {
            unsigned x = i & 3, z = i >> 2 & 3, y = i >> 4;
            unsigned v = climate.words[entry(&climate, grid == 4 ? (unsigned)i
                                                 : (y * 4 + 2) * 256 + (z * 4 + 2) * 16 + x * 4 + 2)];
            // A biome below the surface would reveal a cave.
            if (surface && hidden[(y * 4 + 2) * 256 + (z * 4 + 2) * 16 + x * 4 + 2])
                v = sky_biome[i & 15];
            sky_biome[i & 15] = quarts[i] = v;
        }
        out_packed(&o, quarts, 64, 1);
        out_light(&o, light, surface ? hidden : NULL);
        out_light(&o, sky, surface ? hidden : NULL);
        count++;
    }
    Out body = {column_body, 0, sizeof column_body};
    out_varint(&body, count ? dictionary_n : 0);
    for (unsigned i = 0; count && i < dictionary_n; i++) {
        out_varint(&body, dictionary[i].len);
        out_bytes(&body, dictionary_bytes + dictionary[i].at, dictionary[i].len);
    }
    out_varint(&body, count);
    out_bytes(&body, o.p, o.n);
    return o.cap && body.cap ? body.n : 0;
}
