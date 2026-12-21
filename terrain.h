// Anvil snapshots use named roots. Event compounds omit the root name.
typedef struct {
    const uint8_t *p;
    unsigned n;
} Text;
typedef struct {
    Text name, value;
    unsigned next, type, count;
} Tag;
static Tag chunk_tags[16384], *tags = chunk_tags;
static unsigned capacity = 16384;
static unsigned ntags;
static uint8_t snapshot[1048576];
static const uint8_t *cursor, *limit;
static int bad;

static int equal(Text a, Text b) {
    if (a.n != b.n)
        return 0;
    for (unsigned i = 0; i < a.n; i++)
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
    for (unsigned i = 0; i < text.n; i++)
        name->data[name->n++] = text.p[i];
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
    unsigned size, bits, per;
    uint64_t words[1024];
    Name names[4096];
} Palette;
static Palette blocks, biomes;

static int unpack(Palette *p, unsigned t, unsigned min_bits) {
    unsigned list = FIELD(t, "palette");
    if (!list || !tags[list].count || tags[list].count > 4096)
        return 0;
    p->size = 0;
    CHILDREN(i, list) if (!state_name(i, &p->names[p->size++])) return 0;
    if (p->size == 1)
        return 1;
    unsigned bits = min_bits;
    while ((1u << bits) < p->size)
        bits++;
    p->bits = bits;
    p->per = 64 / bits;
    Text data = tags[FIELD(t, "data")].value;
    unsigned n = (4096 + p->per - 1) / p->per;
    if (data.n != 8 * n)
        return 0;
    for (unsigned i = 0; i < n; i++)
        p->words[i] = read_be(data.p + i * 8, 8);
    return 1;
}

static unsigned index_at(Palette *p, unsigned i) {
    if (p->size == 1)
        return 0;
    return (p->words[i / p->per] >> ((i % p->per) * p->bits)) & ((1u << p->bits) - 1);
}

static Name mapping[4096];
static uint16_t slots[8192];
static unsigned count;
static int intern(Name *biome, Name *block) {
    Name key;
    key.n = 0;
    if (!add(&key, (Text){biome->data, biome->n}) || !add(&key, (Text){TEXT("_DH-BSW_")}) ||
        !add(&key, (Text){block->data, block->n}))
        return -1;
    unsigned hash = 0;
    for (unsigned i = 0; i < key.n; i++)
        hash = hash * 31 + key.data[i];
    unsigned slot = hash % 8192;
    while (slots[slot]) {
        unsigned id = slots[slot] - 1;
        if (equal((Text){mapping[id].data, mapping[id].n}, (Text){key.data, key.n}))
            return id;
        slot = (slot + 1) % 8192;
    }
    if (count == 4096)
        return -1;
    slots[slot] = count + 1;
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
    Run runs[192];
} Column;
static Column columns[4096];
static unsigned sections[256];
static int floor_y, layer;
static uint8_t above[256];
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
    for (int i = 0; i < 256; i++) {
        sections[i] = 0;
        above[i] = sky ? 15 : 0;
    }
    CHILDREN(i, list) {
        unsigned sy = FIELD(i, "Y");
        if (tags[sy].type != 1 || !FIELD(i, "block_states"))
            continue;
        int idx = (int8_t)*tags[sy].value.p - floor_y;
        if (idx < 0 || idx >= 255)
            return 0;
        sections[idx] = i;
        if (idx > layer)
            layer = idx;
    }
    return layer >= 0;
}

static unsigned nibble(Text data, unsigned i, unsigned fallback) {
    return data.n == 2048 ? (data.p[i / 2] >> ((i & 1) * 4)) & 15 : fallback;
}

static int slice(unsigned chunk) {
    unsigned t = sections[layer];
    if (!t)
        return 0;
    if (!unpack(&blocks, FIELD(t, "block_states"), 4) || !unpack(&biomes, FIELD(t, "biomes"), 1))
        return 0;
    Text sky = tags[FIELD(t, "SkyLight")].value;
    Text light = tags[FIELD(t, "BlockLight")].value;
    static uint32_t pairs[512];
    static uint16_t ids[512];
    for (unsigned i = 0; i < 512; i++)
        ids[i] = 0;
    for (unsigned x = 0; x < 16; x++)
        for (unsigned z = 0; z < 16; z++) {
            unsigned col = (chunk / 4 * 16 + x) * 64 + chunk % 4 * 16 + z;
            Column *c = &columns[col];
            unsigned a = z * 16 + x;
            for (int y = 15; y >= 0; y--) {
                unsigned i = y * 256 + a;
                unsigned b = index_at(&blocks, i), m = index_at(&biomes, i);
                if (b >= blocks.size || m >= biomes.size)
                    return 0;
                unsigned key = m * 4096 + b, slot = (m * 31 + b) % 512;
                if (!ids[slot] || pairs[slot] != key) {
                    int id = intern(&biomes.names[m], &blocks.names[b]);
                    if (id < 0)
                        return 0;
                    pairs[slot] = key;
                    ids[slot] = id + 1;
                }
                unsigned id = ids[slot] - 1, bottom = layer * 16 + y;
                unsigned illumination = above[a];
                above[a] = (nibble(light, i, 0) << 4) | nibble(sky, i, above[a] & 15);
                Run *last = c->n ? &c->runs[c->n - 1] : 0;
                if (last && last->id == id && last->light == illumination) {
                    last->height++;
                    last->bottom = bottom;
                } else {
                    if (c->n == 192)
                        return 0;
                    c->runs[c->n++] = (Run){id, 1, bottom, illumination};
                }
            }
        }
    layer--;
    return 1;
}
