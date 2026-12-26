// Remembers when each chunk last changed, so a client that already has a chunk isn't sent it again.
typedef struct {
    uint64_t id;
    uint32_t hash, floor; // A change at or before `floor` may be missing from the table.
    int64_t next;
    uint8_t watched, len, name[150];
} World;
static World worlds[32];

typedef struct {
    uint32_t world;
    int32_t x, z;
    uint32_t second;
} Stamp;
#define STAMPS 32768u
static Stamp stamps[STAMPS];
static uint32_t saved_floor;
static int booted, audited;

static unsigned mix(uint32_t a, uint32_t b, uint32_t c) {
    uint64_t v = (a * 0x9e3779b97f4a7c15ull ^ b) * 0xbf58476d1ce4e5b9ull;
    v = (v ^ (v >> 29) ^ c) * 0x94d049bb133111ebull;
    return v ^ (v >> 32);
}

static Text world_text(World *w) { return w ? (Text){w->name, w->len} : (Text){0}; }

static uint32_t now_second(uint64_t ctx) {
    int64_t now;
    return calcite_v1_server_now_millis(ctx, &now) ? 0 : now / 1000;
}

// Looks a world up by handle, and starts to record its changes when it is new.
static World *world_of(uint64_t ctx, uint64_t id) {
    World *free = NULL;
    for (unsigned i = 0; id && i < 32; i++) {
        if (worlds[i].id == id)
            return &worlds[i];
        if (!worlds[i].id && !free)
            free = &worlds[i];
    }
    if (!id || !free)
        return NULL;
    int n = calcite_v1_world_name(ctx, id, free->name, sizeof free->name);
    if (n <= 0 || n > (int)sizeof free->name)
        return NULL;
    free->len = n;
    free->hash = 2166136261u;
    for (int i = 0; i < n; i++)
        free->hash = (free->hash ^ free->name[i]) * 16777619u;
    free->next = 0;
    free->floor = saved_floor ? saved_floor : now_second(ctx);
    free->watched = !calcite_v1_world_changes_watch(ctx, id, 1);
    audited |= free->watched;
    free->id = id;
    return free;
}

static Stamp *stamp_at(World *w, int x, int z) {
    unsigned slot = mix(w->hash, x, z) % STAMPS;
    for (unsigned i = 0; i < 8; i++) {
        Stamp *s = &stamps[(slot + i) % STAMPS];
        if (s->second && s->world == w->hash && s->x == x && s->z == z)
            return s;
    }
    return NULL;
}

static void stamp(World *w, int x, int z, uint32_t second) {
    Stamp *s = stamp_at(w, x, z);
    if (!s) {
        unsigned slot = mix(w->hash, x, z) % STAMPS;
        for (unsigned i = 0; i < 8; i++) {
            Stamp *other = &stamps[(slot + i) % STAMPS];
            if (!s || other->second < s->second)
                s = other;
        }
        // The oldest entry goes. Its world can no longer vouch for anything that old.
        for (unsigned i = 0; s->second && i < 32; i++)
            if (worlds[i].id && worlds[i].hash == s->world && worlds[i].floor < s->second)
                worlds[i].floor = s->second;
        *s = (Stamp){w->hash, x, z, 0};
    }
    s->second = second;
}

// A change in the same second as the client's copy may be newer than the copy.
static int unchanged(World *w, int x, int z, int64_t second) {
    if (!w || !w->watched || second <= w->floor)
        return 0;
    Stamp *s = stamp_at(w, x, z);
    return !s || s->second < second;
}

static int known_change(World *w, int x, int z, int64_t second) {
    Stamp *s = w ? stamp_at(w, x, z) : NULL;
    return s && s->second >= second;
}

// Saved records are unnamed NBT compounds. The table is written once, as the server stops.
static uint8_t record[STAMPS * sizeof(Stamp) + 64];

static void save_stamps(uint64_t ctx, int clean) {
    unsigned n = 0, at = 24;
    uint32_t floor = 0;
    for (unsigned i = 0; i < 32; i++)
        if (worlds[i].id && worlds[i].floor > floor)
            floor = worlds[i].floor;
    clean &= booted && audited && floor;
    for (unsigned i = 0; clean && i < STAMPS; i++)
        if (stamps[i].second > floor)
            memcpy(record + at + 16 * n++, &stamps[i], 16);
    static const uint8_t head[] = {10, 3, 0, 5, 'f', 'l', 'o', 'o', 'r', 0, 0, 0, 0, 7, 0, 4, 'd', 'a', 't', 'a'};
    memcpy(record, head, sizeof head);
    if (!clean)
        floor = 0;
    for (unsigned k = 0; k < 4; k++) {
        record[9 + k] = floor >> (24 - 8 * k);
        record[20 + k] = (n * 16) >> (24 - 8 * k);
    }
    record[at + 16 * n] = 0;
    calcite_v1_data_write(ctx, CALCITE_V1_DATA_OWNER_GLOBAL, 0, CALCITE_V1_LIFETIME_SAVED, TEXT("changes"),
                          record, at + 16 * n + 1);
}

// Runs on the first tick, and again after a fault replaced the plugin's memory.
static void boot(uint64_t ctx) {
    if (booted)
        return;
    int n = calcite_v1_data_read(ctx, CALCITE_V1_DATA_OWNER_GLOBAL, 0, CALCITE_V1_LIFETIME_SAVED, TEXT("changes"),
                                 record, sizeof record);
    if (n >= 25 && n <= (int)sizeof record && record[0] == 10 && record[1] == 3 && record[13] == 7) {
        saved_floor = read_be(record + 9, 4);
        unsigned size = read_be(record + 20, 4);
        for (unsigned at = 24; saved_floor && size == (unsigned)n - 25 && at + 16 < (unsigned)n; at += 16) {
            Stamp s;
            memcpy(&s, record + at, 16);
            unsigned slot = mix(s.world, s.x, s.z) % STAMPS;
            for (unsigned i = 0; i < 8; i++)
                if (!stamps[(slot + i) % STAMPS].second) {
                    stamps[(slot + i) % STAMPS] = s;
                    break;
                } else if (i == 7 && s.second > saved_floor)
                    saved_floor = s.second;
        }
        if (size != (unsigned)n - 25)
            saved_floor = 0;
    }
    // Until the server stops cleanly, a restart must not trust the table.
    booted = 1;
    save_stamps(ctx, 0);
    static const Text names[] = {{TEXT("minecraft:overworld")}, {TEXT("minecraft:the_nether")},
                                 {TEXT("minecraft:the_end")}};
    for (unsigned i = 0; i < 3; i++) {
        uint64_t id;
        if (!calcite_v1_world_by_name(ctx, names[i].p, names[i].n, &id))
            world_of(ctx, id);
    }
    // A world loaded later may have changed unseen.
    saved_floor = 0;
}
