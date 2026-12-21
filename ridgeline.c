#include "calcite_v1.h"
#ifdef TRACE
#define MARK(s) calcite_v1_log(ctx, CALCITE_V1_LOG_LEVEL_INFO, TEXT(s))
#else
#define MARK(s) ((void)0)
#endif

#define CURRENT ((uint64_t)CALCITE_V1_HANDLE_CONNECTION << 56)
#define JOB 0x52494447u
#define MAX_PACKET (8u << 20)
#define CACHE 128
#define ARENA (16u << 20)
#define WATCHERS 32
#define JOBS 16
#define TEXT(s) (const uint8_t *)(s), sizeof(s) - 1

static const char channel[] = "distant_horizons:msg";

enum {
    CLOSE = 1,
    LEVEL = 2,
    INIT = 3,
    CONFIG = 4,
    CANCEL = 5,
    ERROR = 6,
    REQUEST = 7,
    RESPONSE = 8,
    UPDATE = 9,
    SPLIT = 10
};

static uint8_t wire[132000], *packet = wire;
static unsigned output_limit = sizeof wire;
static unsigned end;
static int overflow;

#define memcpy __builtin_memcpy
#define memset __builtin_memset
static void put(uint64_t value, unsigned bytes) {
    if (bytes > output_limit - end) {
        overflow = 1;
        return;
    }
    while (bytes)
        packet[end++] = value >> (8 * --bytes);
}

static void bytes(const uint8_t *p, unsigned n) {
    if (n > output_limit - end) {
        overflow = 1;
        return;
    }
    memcpy(packet + end, p, n);
    end += n;
}

static void string(const uint8_t *p, unsigned n) {
    put(n, 2);
    bytes(p, n);
}

static void varint(unsigned n) {
    while (n >= 128) {
        put(n | 128, 1);
        n >>= 7;
    }
    put(n, 1);
}

static void length_at(unsigned offset) {
    if (overflow)
        return;
    unsigned stop = end;
    end = offset;
    put(stop - offset - 4, 4);
    end = stop;
}

static void start(unsigned type) {
    packet = wire;
    output_limit = sizeof wire;
    overflow = 0;
    end = 0;
    put(17, 2);
    put(type, 2);
}

static int send(uint64_t ctx, uint64_t connection) {
    return calcite_v1_custom_payload_send(ctx, connection, TEXT(channel), packet, end);
}

static uint64_t read_be(const uint8_t *p, unsigned n) {
    uint64_t value = 0;
    while (n--)
        value = value * 256 + *p++;
    return value;
}

#include "terrain.h"

typedef struct {
    uint64_t player, pos, timestamp;
    uint32_t future;
    unsigned type, len;
    uint8_t level[150];
} Job;

typedef struct {
    unsigned radius, rate, ttl, generation, updates, slices, mask;
} Config;

static const char defaults[] = "radius = 64\nrequests_per_second = 2\ncache_seconds = 120\n"
                               "generation = 1\nupdates = 1\nslices_per_tick = 24\nanti_xray = 0\n";

static unsigned option(Text file, Text key, unsigned fallback, unsigned min, unsigned max) {
    for (unsigned i = 0; i < file.n;) {
        unsigned stop = i;
        while (stop < file.n && file.p[stop] != '\n')
            stop++;
        unsigned j = i;
        i = stop + 1;
        while (j < stop && file.p[j] == ' ')
            j++;
        if (stop - j < key.n || !equal((Text){file.p + j, key.n}, key))
            continue;
        j += key.n;
        while (j < stop && file.p[j] == ' ')
            j++;
        if (j >= stop || file.p[j++] != '=')
            continue;
        while (j < stop && file.p[j] == ' ')
            j++;
        unsigned value = 0, first = j;
        while (j < stop && file.p[j] >= '0' && file.p[j] <= '9') {
            value = value * 10 + file.p[j++] - '0';
            if (value > max)
                return fallback;
        }
        if (j > first && value >= min)
            return value;
    }
    return fallback;
}

static Config config(uint64_t ctx) {
    uint8_t data[4096];
    int n = calcite_v1_config_read(ctx, data, sizeof data);
    Text file = {data, n > 0 && n <= 4096 ? n : 0};
#define OPT(key, d, lo, hi) option(file, (Text){TEXT(key)}, d, lo, hi)
    return (Config){OPT("radius", 64, 4, 512),
                    OPT("requests_per_second", 2, 1, 20),
                    OPT("cache_seconds", 120, 1, 3600),
                    OPT("generation", 1, 0, 1),
                    OPT("updates", 1, 0, 1),
                    OPT("slices_per_tick", 24, 1, 24),
                    OPT("anti_xray", 0, 0, 1)};
}

static void reject(uint64_t ctx, uint64_t conn, uint32_t future, unsigned reason) {
    start(ERROR);
    put(future, 4);
    put(reason, 4);
    switch (reason) {
    case 0:
        string(TEXT("Ridgeline request limit reached"));
        break;
    case 1:
        string(TEXT("Outside Ridgeline range"));
        break;
    case 3:
        string(TEXT("Request a detail 6 section"));
        break;
    default:
        string(TEXT("Ridgeline could not read or deliver this section"));
        break;
    }
    send(ctx, conn);
}

static int valid_level(const uint8_t *p, unsigned n, int encoded) {
    if (!n || n > 150)
        return 0;
    unsigned colon = 0;
    for (unsigned i = 0; i < n; i++) {
        unsigned c = p[i];
        if (c == ':' && i && i + 1 < n && !colon) {
            colon = 1;
            continue;
        }
        if (encoded && (c == 'D' || (colon && c == 'S')))
            continue;
        if ((c < 'a' || c > 'z') && (c < '0' || c > '9') && c != '_' && c != '-' && c != '.' &&
            !(colon && c == '/'))
            return 0;
    }
    return colon;
}

// DH level keys disallow dots and slashes even though dimension IDs allow both.
static void normalize(uint8_t *level, unsigned len) {
    for (unsigned i = 0; i < len; i++)
        if (level[i] == '.' || level[i] == '/')
            level[i] = level[i] == '.' ? 'D' : 'S';
}

static void receive(uint64_t ctx, const uint8_t *p, unsigned n) {
    if (n < 4 || read_be(p, 2) != 17)
        return;
    unsigned type = read_be(p + 2, 2);
    if (type == CONFIG && n == 43) {
        Config c = config(ctx);
        start(CONFIG);
        put(2, 1); // CHUNKS_ONLY
        put(c.radius, 4);
        put(0, 4);
        put(0, 4);
        put(0, 4);
        put(c.rate, 4);
        put(c.updates, 1);
        put(c.radius, 4);
        put(1, 1);
        put(c.radius, 4);
        put(c.rate, 4);
        put(0, 4);
        send(ctx, CURRENT);
    } else if (type == INIT && n >= 6 && read_be(p + 4, 2) == n - 6 && valid_level(p + 6, n - 6, 0)) {
        int64_t now;
        if (calcite_v1_server_now_millis(ctx, &now))
            return;
        start(LEVEL);
        string(p + 6, n - 6);
        string(TEXT(""));
        string(p + 6, n - 6);
        normalize(packet + end - (n - 6), n - 6);
        put(now, 8);
        send(ctx, CURRENT);
    } else if ((type == REQUEST && n >= 19) || (type == CANCEL && n == 8) || type == CLOSE) {
        Job j = {.future = type == CLOSE ? 0 : read_be(p + 4, 4), .type = type};
        if (type == REQUEST) {
            j.len = read_be(p + 8, 2);
            if (j.len > n - 19 || !valid_level(p + 10, j.len, 1))
                return;
            unsigned sync = p[18 + j.len];
            if (sync > 1 || n != 19 + j.len + sync * 8)
                return;
            j.pos = read_be(p + 10 + j.len, 8);
            if ((j.pos & 255) != 6) {
                reject(ctx, CURRENT, j.future, (j.pos & 255) > 6 ? 3 : 2);
                return;
            }
            if (sync)
                j.timestamp = read_be(p + 19 + j.len, 8);
            memcpy(j.level, p + 10, j.len);
        }
        if (!calcite_v1_connection_player(ctx, CURRENT, &j.player) &&
            calcite_v1_message_send(ctx, CALCITE_V1_MESSAGE_TARGET_PLAYER, j.player, JOB, (uint8_t *)&j,
                                    sizeof j, 0) &&
            type == REQUEST)
            reject(ctx, CURRENT, j.future, 2);
    }
}

#include "encode.h"

typedef struct {
    uint64_t world, pos, watchers[WATCHERS];
    unsigned next, len;
    int64_t time;
    Beams beams;
    unsigned base, mask, refresh;
    uint64_t version;
} Entry;
static Entry cache[CACHE];
static unsigned victim, head, refresh_count;
static uint8_t arena[ARENA];
static uint64_t revision;

// Entries share a circular buffer so small sections consume only their actual size.
static Entry *store(uint64_t world, uint64_t pos) {
    if (head + saved > ARENA)
        head = 0;
    Entry *e = 0;
    for (unsigned i = 0; i < CACHE; i++) {
        Entry *entry = &cache[i];
        if (entry->world == world && entry->pos == pos)
            e = entry;
        if (entry->base < head + saved && head < entry->base + entry->len)
            entry->len = 0;
    }
    if (!e) {
        e = &cache[victim++ % CACHE];
        if (e->refresh)
            refresh_count--;
        memset(e, 0, sizeof *e);
    }
    e->world = world;
    e->pos = pos;
    e->time = created;
    e->mask = surface_only;
    e->version = ++revision;
    e->base = head;
    e->len = saved;
    e->beams = beams;
    memcpy(arena + head, dto, saved);
    head += saved;
    return e;
}
typedef struct {
    Job job;
    uint64_t world, task, order, version;
    unsigned offset, started;
    int64_t deadline;
} Pending;
static Pending queue[JOBS];
static uint64_t serial;
static unsigned active = JOBS, chunk;
static int64_t last_step = -1;
static int reading, encoding, dirty;
static uint32_t update_id;

static int coordinate(uint64_t bits) { return (int)((bits & 0x0fffffff) ^ 0x08000000) - 0x08000000; }

static int eligible(uint64_t ctx, uint64_t player, uint64_t world, uint64_t pos, unsigned radius) {
    CalciteV1Location loc;
    if (calcite_v1_player_location(ctx, player, (uint8_t *)&loc, sizeof loc) != sizeof loc ||
        loc.world != world)
        return 0;
    double x = coordinate(pos >> 8) * 64.0, z = coordinate(pos >> 36) * 64.0;
    return x >= -30000000 && x <= 30000000 - 64 && z >= -30000000 && z <= 30000000 - 64 &&
           __builtin_fabs(loc.x - x - 32) <= radius * 16 && __builtin_fabs(loc.z - z - 32) <= radius * 16;
}

static int deliver(uint64_t ctx, uint64_t conn, Pending *q, Entry *e) {
    Job *j = &q->job;
    if (q->version != e->version) {
        q->offset = 0;
        q->version = e->version;
    }
    unsigned watcher = 0;
    while (watcher < WATCHERS && e->watchers[watcher] != j->player)
        watcher++;
    if (watcher == WATCHERS)
        e->watchers[e->next++ % WATCHERS] = j->player;
    if (j->timestamp && j->timestamp >= (uint64_t)e->time) {
        start(RESPONSE);
        put(j->future, 4);
        put(0, 1);
        send(ctx, conn);
        return 1;
    }
    unsigned id = j->future;
    unsigned stop = q->offset + 524288;
    while (q->offset < e->len) {
        if (q->offset >= stop)
            return 0;
        unsigned offset = q->offset;
        unsigned n = e->len - offset;
        if (n > 131072)
            n = 131072;
        start(SPLIT);
        put(id, 4);
        put(n, 4);
        bytes(arena + e->base + offset, n);
        put(offset == 0, 1);
        if (send(ctx, conn)) {
            if (j->type == REQUEST)
                reject(ctx, conn, j->future, 2);
            return 1;
        }
        q->offset += n;
    }
    if (j->type == UPDATE) {
        start(UPDATE);
        string(j->level, j->len);
    } else {
        start(RESPONSE);
        put(j->future, 4);
        put(1, 1);
    }
    put(id, 4);
    put(e->beams.n, 4);
    for (unsigned i = 0; i < e->beams.n; i++) {
        Beam b = e->beams.items[i];
        put(b.x, 4);
        put(b.y, 4);
        put(b.z, 4);
        put(b.color, 4);
    }
    send(ctx, conn);
    return 1;
}

static void finish(unsigned index) {
    queue[index].job.player = 0;
    if (active == index)
        active = JOBS;
}

static int schedule(uint64_t ctx, unsigned index, unsigned delay) {
    Pending *q = &queue[index];
    return calcite_v1_task_schedule(ctx, CALCITE_V1_TASK_OWNER_PLAYER, q->job.player, delay, 0, JOB + index,
                                    (uint8_t *)&q->job, sizeof(Job), &q->task);
}

// Limit both cached and uncached requests. Keep separate sync and generation windows.
static int allow(uint64_t player, int64_t tick, unsigned rate, int sync) {
    static struct {
        uint64_t player;
        int64_t tick;
        unsigned used[2];
    } windows[256];
    unsigned slot = (unsigned)player % 256;
    for (unsigned i = 0; i < 256; i++, slot = (slot + 1) % 256) {
        if (!windows[slot].player || tick - windows[slot].tick >= 20) {
            windows[slot].player = player;
            windows[slot].tick = tick;
            windows[slot].used[0] = windows[slot].used[1] = 0;
        }
        if (windows[slot].player == player) {
            if (windows[slot].used[sync] >= rate)
                return 0;
            windows[slot].used[sync]++;
            return 1;
        }
    }
    return 0;
}

static void enqueue(uint64_t ctx, Job *j, uint64_t world, int64_t tick) {
    unsigned free_slot = JOBS, owned = 0;
    uint64_t conn;
    if (calcite_v1_player_connection(ctx, j->player, &conn))
        return;
    for (unsigned i = 0; i < JOBS; i++) {
        Pending *q = &queue[i];
        uint64_t live;
        if (q->job.player && calcite_v1_player_connection(ctx, q->job.player, &live))
            finish(i);
        if (!q->job.player) {
            free_slot = i;
            continue;
        }
        if (q->job.player != j->player)
            continue;
        if (j->type == CLOSE) {
            calcite_v1_task_cancel(ctx, q->task);
            finish(i);
            continue;
        }
        if (j->type == UPDATE && q->world == world && q->job.pos == j->pos)
            return;
        if (q->job.type == REQUEST)
            owned++;
        if (q->job.future == j->future && q->job.type != UPDATE) {
            if (j->type == CANCEL) {
                calcite_v1_task_cancel(ctx, q->task);
                finish(i);
            }
            return;
        }
    }
    if (j->type == CLOSE) {
        for (unsigned i = 0; i < CACHE; i++)
            for (unsigned k = 0; k < WATCHERS; k++)
                if (cache[i].watchers[k] == j->player)
                    cache[i].watchers[k] = 0;
        return;
    }
    if (j->type == CANCEL)
        return;
    Config c = config(ctx);
    if (!eligible(ctx, j->player, world, j->pos, c.radius)) {
        if (j->type == REQUEST)
            reject(ctx, conn, j->future, 1);
        return;
    }
    if (free_slot == JOBS || (j->type == REQUEST && owned >= c.rate) ||
        (j->type == REQUEST && !allow(j->player, tick, c.rate, j->timestamp != 0))) {
        if (j->type == REQUEST)
            reject(ctx, conn, j->future, 0);
        return;
    }
    Pending *q = &queue[free_slot];
    q->job = *j;
    q->started = q->offset = q->version = 0;
    q->world = world;
    q->order = ++serial;
    q->deadline = tick + JOBS * 600;
    if (schedule(ctx, free_slot, j->type == UPDATE ? 5 : 1)) {
        finish(free_slot);
        if (j->type == REQUEST)
            reject(ctx, conn, j->future, 2);
    }
}

// One ticket covers a chunk for 100 ticks. Ask for the next chunk before
// finishing the current one, so generation overlaps snapshot processing.
static int progress(uint64_t ctx, Pending *q, Config c, int64_t now) {
    Job *j = &q->job;
    if (encoding) {
        MARK("encoding");
        return encode_batch(j->pos);
    }
    int x = coordinate(j->pos >> 8) * 64, z = coordinate(j->pos >> 36) * 64;
    static unsigned first_beam;
    if (!reading) {
        int cx = x / 16 + (int)chunk / 4, cz = z / 16 + (int)chunk % 4;
        int32_t y;
        MARK("terrain lookup");
        int status =
            calcite_v1_terrain_top_y(ctx, q->world, cx * 16, cz * 16, CALCITE_V1_HEIGHTMAP_WORLD_SURFACE, &y);
        if (status == CALCITE_V1_STATUS_PENDING && c.generation) {
            MARK("ticket request");
            for (unsigned k = chunk; k < 16 && k < chunk + 4; k++) {
                int bx = x + (k / 4) * 16, bz = z + (k % 4) * 16;
                if (calcite_v1_terrain_top_y(ctx, q->world, bx, bz, CALCITE_V1_HEIGHTMAP_WORLD_SURFACE, &y) ==
                    CALCITE_V1_STATUS_PENDING) {
                    int rc = calcite_v1_terrain_request(ctx, q->world, bx, bz);
                    if (rc == CALCITE_V1_STATUS_BUDGET_EXCEEDED)
                        break;
                    if (rc && rc != CALCITE_V1_STATUS_PENDING)
                        return -1;
                }
            }
            return 0;
        }
        if (status)
            return -1;
        uint64_t handle, buffer;
        MARK("chunk lookup");
        if (calcite_v1_chunk_at(ctx, q->world, cx, cz, &handle))
            return -1;
        MARK("chunk snapshot");
        if (calcite_v1_chunk_nbt_read(ctx, handle, &buffer))
            return -1;
        MARK("scratch read");
        int n = calcite_v1_scratch_read(ctx, buffer, 0, sizeof snapshot, snapshot, sizeof snapshot);
        calcite_v1_scratch_free(ctx, buffer);
        Text level = {j->level, j->len};
        int sky = !IS(level, "minecraft:the_nether") && !IS(level, "minecraft:the_end");
        MARK("parse snapshot");
        if (n <= 0 || n >= (int)sizeof snapshot || !prepare(n, sky))
            return -1;
        first_beam = beams.n;
        if (!surface_only)
            collect_beacons(cx, cz);
        memset(covered, 0, sizeof covered);
        reading = 1;
        if (n > 131072)
            return 0;
    }
    MARK("sample slices");
    unsigned work = 0;
    for (unsigned i = 0; i < c.slices && layer >= 0 && work < 60; i++) {
        int cost = slice(chunk);
        if (!cost)
            return -1;
        work += cost;
    }
    if (layer < 0) {
        tint(chunk, first_beam);
        reading = 0;
        if (++chunk == 16) {
            begin_encoding(j->pos, now);
            encoding = 1;
        }
    }
    return 0;
}

static void step(uint64_t ctx, unsigned i, Job *j, int64_t tick) {
    Pending *q = &queue[i];
    if (!q->job.player || q->job.player != j->player || q->job.future != j->future || q->job.pos != j->pos)
        return;
    int64_t now;
    uint64_t conn;
    if (calcite_v1_player_connection(ctx, j->player, &conn)) {
        finish(i);
        return;
    }
    Config c = config(ctx);
    if (tick > q->deadline || calcite_v1_server_now_millis(ctx, &now) ||
        !eligible(ctx, j->player, q->world, j->pos, c.radius))
        goto failed;

    if (active != i) {
        for (unsigned k = 0; k < CACHE; k++) {
            Entry *e = &cache[k];
            if (e->world == q->world && e->pos == j->pos && e->mask == c.mask && e->len &&
                (q->version == e->version || now - e->time < c.ttl * 1000)) {
                if (deliver(ctx, conn, q, e))
                    finish(i);
                else if (schedule(ctx, i, 1))
                    goto failed;
                return;
            }
        }
        if (active != JOBS) {
            uint64_t live;
            if (calcite_v1_player_connection(ctx, queue[active].job.player, &live) ||
                tick > queue[active].deadline)
                finish(active);
            else if (!schedule(ctx, i, 5))
                return;
            else
                goto failed;
        }
        // A newly arrived request must not jump ahead of a sleeping retry.
        for (unsigned k = 0; k < JOBS; k++) {
            if (!queue[k].job.player || queue[k].order >= q->order)
                continue;
            uint64_t live;
            if (calcite_v1_player_connection(ctx, queue[k].job.player, &live) || tick > queue[k].deadline) {
                finish(k);
                continue;
            }
            if (!schedule(ctx, i, 2))
                return;
            goto failed;
        }
        surface_only = c.mask;
        active = i;
        if (!q->started)
            q->deadline = tick + 600;
        q->started = 1;
        chunk = reading = encoding = count = dirty = beams.n = 0;
        memset(slots, 0, sizeof slots);
        for (unsigned k = 0; k < 4096; k++)
            columns[k].n = 0;
    }
    if (surface_only != (int)c.mask)
        goto failed;
    if (tick != last_step) {
        last_step = tick;
        MARK("progress");
        int result = progress(ctx, q, c, now);
        if (result < 0) {
            MARK("failed");
            goto failed;
        }
        if (result && dirty) {
            active = JOBS;
            if (!schedule(ctx, i, 1))
                return;
            goto failed;
        }
        if (result) {
            MARK("delivery");
            Entry *e = store(q->world, j->pos);
            active = JOBS;
            if (deliver(ctx, conn, q, e))
                finish(i);
            else if (schedule(ctx, i, 1))
                goto failed;
            return;
        }
    }
    if (!schedule(ctx, i, 1))
        return;
failed:
    if (j->type == REQUEST)
        reject(ctx, conn, j->future, 2);
    finish(i);
}

// Keep subscriptions when the byte ring wraps. Drain a few updates as queue slots open.
static void refresh(uint64_t ctx, int64_t tick) {
    if (!refresh_count)
        return;
    unsigned free = 0;
    for (unsigned i = 0; i < JOBS; i++)
        if (!queue[i].job.player)
            free++;
    if (free > 4)
        free = 4;
    for (unsigned k = 0; k < CACHE && free; k++) {
        Entry *e = &cache[k];
        if (!e->refresh)
            continue;
        Job j = {.type = UPDATE, .pos = e->pos};
        int len = calcite_v1_world_name(ctx, e->world, j.level, sizeof j.level);
        if (len <= 0 || len > 150) {
            e->refresh = 0;
            refresh_count--;
            continue;
        }
        j.len = len;
        normalize(j.level, j.len);
        while (e->refresh && free) {
            unsigned w = __builtin_ctz(e->refresh);
            e->refresh &= e->refresh - 1;
            if (!e->watchers[w])
                continue;
            j.player = e->watchers[w];
            j.future = ++update_id | 0x80000000u;
            enqueue(ctx, &j, e->world, tick);
            free--;
        }
        if (!e->refresh)
            refresh_count--;
    }
}

static void changed(uint64_t ctx, int64_t tick, unsigned n) {
    static uint8_t input[65536];
    if (n > sizeof input || calcite_v1_event_cancelled(ctx) ||
        calcite_v1_invocation_input(ctx, input, n) != (int)n)
        return;
    // Keep the in-flight chunk's NBT index intact while parsing event fields.
    static Tag events[4096];
    Tag *saved_tags = tags;
    tags = events;
    capacity = 4096;
    cursor = input;
    limit = input + n;
    ntags = 1;
    bad = 0;
    if (number(1) == 10)
        parse(10, (Text){0}, 0);
    else
        bad = 1;
    Text player = {0}, world = {0};
    int minx = 30000000, minz = 30000000, maxx = -30000000, maxz = -30000000;
    if (!bad) {
        player = tags[FIELD(1, "player")].value;
        world = tags[FIELD(1, "world")].value;
        unsigned list = FIELD(1, "blocks");
        // Include both ends of a piston movement, even across a section boundary.
        for (unsigned pass = 0; pass < 2; pass++) {
            unsigned i = pass ? list + 1 : FIELD(1, "pos");
            unsigned stop = pass ? tags[list].next : i + 1;
            for (; i < stop; i = tags[i].next) {
                if (!i)
                    break;
                Text pos = tags[i].value;
                if (pos.n != 12)
                    continue;
                int x = (int)read_be(pos.p, 4), z = (int)read_be(pos.p + 8, 4);
                if (x < -30000000 || x > 30000000 || z < -30000000 || z > 30000000)
                    continue;
                if (x < minx)
                    minx = x;
                if (z < minz)
                    minz = z;
                if (x > maxx)
                    maxx = x;
                if (z > maxz)
                    maxz = z;
            }
        }
        int pad = list && FIELD(1, "extending") ? 1 : 0;
        minx = (minx - pad) >> 6;
        minz = (minz - pad) >> 6;
        maxx = (maxx + pad) >> 6;
        maxz = (maxz + pad) >> 6;
    }
    tags = saved_tags;
    capacity = 65536;
    if (minx > maxx || minz > maxz)
        return;
    CalciteV1Location loc;
    if (world.n == 8)
        loc.world = read_be(world.p, 8);
    else if (player.n != 8 ||
             calcite_v1_player_location(ctx, read_be(player.p, 8), (uint8_t *)&loc, sizeof loc) != sizeof loc)
        return;
    if (active != JOBS && queue[active].world == loc.world) {
        int x = coordinate(queue[active].job.pos >> 8), z = coordinate(queue[active].job.pos >> 36);
        if (x >= minx && x <= maxx && z >= minz && z <= maxz)
            dirty = 1;
    }
    int updates = config(ctx).updates;
    for (unsigned k = 0; k < CACHE; k++) {
        Entry *e = &cache[k];
        int x = coordinate(e->pos >> 8), z = coordinate(e->pos >> 36);
        if (!e->version || e->world != loc.world || x < minx || x > maxx || z < minz || z > maxz)
            continue;
        e->len = 0;
        if (!updates || e->refresh)
            continue;
        for (unsigned w = 0; w < WATCHERS; w++)
            if (e->watchers[w])
                e->refresh |= 1u << w;
        if (e->refresh)
            refresh_count++;
    }
    refresh(ctx, tick);
}

uint32_t calcite_v1_plugin_abi(void) { return CALCITE_V1_ABI_VERSION; }
int32_t calcite_v1_on_load(uint64_t ctx) {
    uint64_t sub;
    int rc = calcite_v1_config_write_default(ctx, TEXT(defaults));
    static const unsigned events[] = {CALCITE_V1_EVENT_BLOCK_BREAK, CALCITE_V1_EVENT_BLOCK_PLACE,
                                      CALCITE_V1_EVENT_PISTON_MOVE, CALCITE_V1_EVENT_FALLING_BLOCK_LAND,
                                      CALCITE_V1_EVENT_EXPLOSION};
    for (unsigned i = 0; !rc && i < sizeof events / sizeof events[0]; i++)
        rc = calcite_v1_event_subscribe(ctx, events[i], CALCITE_V1_PRIORITY_OBSERVE, &sub);
    if (!rc)
        rc = calcite_v1_channel_register(ctx, TEXT(channel), 1u << CALCITE_V1_PROTOCOL_STATE_PLAY);
    return rc;
}
int32_t calcite_v1_on_unload(uint64_t ctx) {
    (void)ctx;
    return 0;
}

static int resolve(uint64_t ctx, Job *j, uint64_t *world) {
    uint8_t raw[150];
    for (unsigned i = 0; i < j->len; i++)
        raw[i] = j->level[i] == 'D' ? '.' : j->level[i] == 'S' ? '/' : j->level[i];
    return !calcite_v1_world_by_name(ctx, raw, j->len, world);
}

int32_t calcite_v1_on_call(uint64_t ctx, uint32_t kind, uint64_t target, uint32_t n) {
    int64_t tick;
    if (calcite_v1_server_tick(ctx, &tick))
        return 0;
    if (kind == CALCITE_V1_CALL_KIND_EVENT) {
        changed(ctx, tick, n);
        return 0;
    }
    if (kind == CALCITE_V1_CALL_KIND_MESSAGE && target != JOB) {
        uint8_t input[192];
        if (n <= sizeof input && calcite_v1_invocation_input(ctx, input, n) == (int)n)
            receive(ctx, input, n);
        return 0;
    }
    Job j;
    if (n != sizeof j || calcite_v1_invocation_input(ctx, (uint8_t *)&j, n) != (int)n || j.len > 150)
        return 0;
    if (kind == CALCITE_V1_CALL_KIND_TASK && target >= JOB && target < JOB + JOBS) {
        step(ctx, target - JOB, &j, tick);
        refresh(ctx, tick);
    } else if (kind == CALCITE_V1_CALL_KIND_MESSAGE && target == JOB) {
        uint64_t world = 0;
        if (j.type == CANCEL || j.type == CLOSE || (j.type == REQUEST && resolve(ctx, &j, &world)))
            enqueue(ctx, &j, world, tick);
        else if (j.type == REQUEST) {
            uint64_t conn;
            if (!calcite_v1_player_connection(ctx, j.player, &conn))
                reject(ctx, conn, j.future, 2);
        }
    }
    return 0;
}
