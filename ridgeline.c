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
#define JOBS 80
#define BEAT 0x42454154u
#define BEATS 4
#define FILE_LIMIT (1u << 20)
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
    uint8_t sync;
    uint32_t receipt;
} Job;

// Keep a request until its player callback accepts it. Late copies must not start a second job.
static struct { Job job; uint64_t connection; int64_t sent, expires; } inbox[JOBS];
static uint32_t receipt;

static int post(uint64_t ctx, Job *j) {
    return calcite_v1_message_send(ctx, CALCITE_V1_MESSAGE_TARGET_PLAYER, j->player, JOB,
                                   (uint8_t *)j, sizeof *j, 0);
}

typedef struct {
    unsigned radius, rate, ttl, generation, updates, slices, mask, baked, flight;
} Config;

static const char defaults[] = "radius = 64\nrequests_per_second = 2\ncache_seconds = 120\n"
                               "generation = 1\nupdates = 1\nslices_per_tick = 48\nanti_xray = 0\nbaked_overworld = 0\nflight_prefetch = 0\n";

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
                    OPT("requests_per_second", 2, 1, 64),
                    OPT("cache_seconds", 120, 1, 3600),
                    OPT("generation", 1, 0, 1),
                    OPT("updates", 1, 0, 1),
                    OPT("slices_per_tick", 48, 1, 96),
                    OPT("anti_xray", 0, 0, 1),
                    OPT("baked_overworld", 0, 0, 1),
                    OPT("flight_prefetch", 0, 0, 1)};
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

static unsigned sync_rate(Config c) {
    return c.baked && c.rate > 4 ? 4 : c.rate;
}

static void receive(uint64_t ctx, const uint8_t *p, unsigned n, int64_t tick) {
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
        put(c.baked && !c.mask && c.radius > 24 ? 24 : c.radius, 4);
        put(sync_rate(c), 4);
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
            j.sync = sync;
            if (sync)
                j.timestamp = read_be(p + 19 + j.len, 8);
            memcpy(j.level, p + 10, j.len);
        }
        if (calcite_v1_connection_player(ctx, CURRENT, &j.player))
            return;
        unsigned slot = JOBS;
        for (unsigned i = 0; i < JOBS; i++) {
            Job *old = &inbox[i].job;
            if (old->player == j.player && (type == CLOSE || old->future == j.future)) {
                if (type == REQUEST)
                    return;
                old->player = 0;
            }
            if (!old->player)
                slot = i;
        }
        if (type != REQUEST) {
            post(ctx, &j);
            return;
        }
        if (slot == JOBS) {
            reject(ctx, CURRENT, j.future, 0);
            return;
        }
        if (calcite_v1_player_connection(ctx, j.player, &inbox[slot].connection)) {
            reject(ctx, CURRENT, j.future, 2);
            return;
        }
        j.receipt = ++receipt;
        inbox[slot].job = j;
        inbox[slot].sent = tick;
        inbox[slot].expires = tick + 600;
        if (post(ctx, &j)) {
            inbox[slot].job.player = 0;
            reject(ctx, CURRENT, j.future, 2);
        }
    }
}

#include "encode.h"

typedef struct {
    uint64_t world, pos, watchers[WATCHERS];
    unsigned next, len;
    int64_t time, cached_at;
    Beams beams;
    unsigned base, mask, refresh;
    uint64_t version;
} Entry;
static Entry cache[CACHE];
static unsigned victim, head, refresh_count;
static uint8_t arena[ARENA];
static uint64_t revision;

// Entries share a circular buffer so small sections consume only their actual size.
static Entry *store(uint64_t world, uint64_t pos, const uint8_t *data, unsigned len,
                    int64_t timestamp, unsigned mask, const Beams *metadata) {
    if (head + len > ARENA)
        head = 0;
    Entry *e = 0;
    for (unsigned i = 0; i < CACHE; i++) {
        Entry *entry = &cache[i];
        if (entry->world == world && entry->pos == pos)
            e = entry;
        if (entry->base < head + len && head < entry->base + entry->len)
            entry->len = 0;
    }
    if (!e) {
        e = &cache[victim++ % CACHE];
        if (e->refresh)
            refresh_count--;
        memset(e, 0, sizeof *e);
    }
    e->len = 0;
    e->world = world;
    e->pos = pos;
    e->time = e->cached_at = timestamp;
    e->mask = mask;
    e->version = ++revision;
    e->base = head;
    if (metadata)
        e->beams = *metadata;
    else
        e->beams.n = 0;
    memcpy(arena + head, data, len);
    head += len;
    e->len = len;
    return e;
}
typedef struct {
    Job job;
    uint64_t world, task, order, version, file;
    unsigned offset, started, checked, ready, missing, fewest;
    int64_t deadline, file_deadline, retry, last_run, due, task_due, stalled, polled;
} Pending;
#define UNCHECKED 17 // More chunks than a section has
#define STALL_LIMIT 600 // Ticks without a new chunk before a section fails
static Pending queue[JOBS];
static uint64_t serial;
static unsigned active = JOBS, chunk;
static int reading, encoding, dirty;
// An interrupted WASM call can leave persistent memory between two writes.
static volatile int sampling;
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

static int deliver(uint64_t ctx, uint64_t conn, Pending *q, Entry *e, int64_t tick) {
    // Limit bursts when a batch of disk reads finishes together.
    static int64_t sent_tick = -1;
    static unsigned remaining;
    if (tick != sent_tick) {
        sent_tick = tick;
        remaining = 2u << 20;
    }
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
        if (n > remaining)
            return 0;
        remaining -= n;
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

static void cancel_task(uint64_t ctx, Pending *q) {
    if (q->task)
        calcite_v1_task_cancel(ctx, q->task);
    q->task = 0;
}

static void finish(uint64_t ctx, unsigned index) {
    cancel_task(ctx, &queue[index]);
    queue[index].job.player = 0;
    if (active == index)
        active = JOBS;
}

static int schedule(uint64_t ctx, unsigned index, unsigned delay, int64_t tick) {
    Pending *q = &queue[index];
    q->due = tick + delay;
    // Keep one task per section. Calcite holds tasks it has no time to run, so extra ones pile up.
    if (q->task && q->task_due <= q->due)
        return 0;
    cancel_task(ctx, q);
    q->task_due = q->due;
    int rc = calcite_v1_task_schedule(ctx, CALCITE_V1_TASK_OWNER_PLAYER, q->job.player, delay, 0, JOB + index,
                                      (uint8_t *)&q->job, sizeof(Job), &q->task);
    if (rc)
        q->task = 0;
    return rc;
}

// DH sends requests in bursts. Refill each player's two buckets every tick.
static int allow(uint64_t player, int64_t tick, unsigned rate, int sync) {
    typedef struct {
        uint64_t player;
        int64_t tick;
        unsigned credit;
    } Bucket;
    static Bucket buckets[2][256];
    unsigned slot = (unsigned)player % 256;
    Bucket *free = NULL;
    for (unsigned i = 0; i < 256; i++, slot = (slot + 1) % 256) {
        Bucket *b = &buckets[sync][slot];
        if (b->player == player) {
            unsigned elapsed = tick - b->tick >= 20 ? 20 : (unsigned)(tick - b->tick);
            b->tick = tick;
            b->credit += elapsed * rate;
            if (b->credit > rate * 20)
                b->credit = rate * 20;
            if (b->credit < 20)
                return 0;
            b->credit -= 20;
            return 1;
        }
        if (!b->player) {
            free = b;
            break;
        }
        if (!free && tick - b->tick >= 20)
            free = b;
    }
    if (!free)
        return 0;
    *free = (Bucket){player, tick, (rate - 1) * 20};
    return 1;
}

static int disk_enabled(Config c, const Job *j) {
    return c.baked && !c.mask && IS(((Text){j->level, j->len}), "minecraft:overworld");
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
            finish(ctx, i);
        if (!q->job.player) {
            free_slot = i;
            continue;
        }
        if (q->job.player != j->player)
            continue;
        if (j->type == CLOSE) {
            finish(ctx, i);
            continue;
        }
        if (j->type == UPDATE && q->world == world && q->job.pos == j->pos)
            return;
        if (q->job.type == REQUEST && q->job.sync == j->sync)
            owned++;
        if (q->job.future == j->future && q->job.type != UPDATE) {
            if (j->type == CANCEL)
                finish(ctx, i);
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
    unsigned rate = j->sync ? sync_rate(c) : c.rate;
    if (free_slot == JOBS || (j->type == REQUEST && owned >= rate) ||
        (j->type == REQUEST && !allow(j->player, tick, rate, j->sync))) {
        if (j->type == REQUEST)
            reject(ctx, conn, j->future, 0);
        return;
    }
    Pending *q = &queue[free_slot];
    q->job = *j;
    q->retry = q->file = q->checked = q->task = 0;
    q->started = q->offset = q->version = q->ready = 0;
    q->missing = q->fewest = UNCHECKED;
    q->stalled = tick + STALL_LIMIT;
    q->polled = tick;
    q->world = world;
    q->order = ++serial;
    q->last_run = tick;
    q->deadline = tick + JOBS * 600;
    if (schedule(ctx, free_slot, j->type == UPDATE ? 5 : 1, tick)) {
        finish(ctx, free_slot);
        if (j->type == REQUEST)
            reject(ctx, conn, j->future, 2);
    }
}

// Oldest section that ran out of terrain tickets. Younger ones leave the next free tickets to it.
static uint64_t short_order;
static int64_t short_until;

// Count the section's missing chunks and ask for all of them, so sections generate side by side.
static int request_chunks(uint64_t ctx, Pending *q, Config c, int64_t tick) {
    int x = coordinate(q->job.pos >> 8) * 64, z = coordinate(q->job.pos >> 36) * 64;
    int32_t y;
    unsigned missing = 0;
    int waiting = tick < short_until && short_order < q->order, full = 0;
    MARK("ticket request");
    for (unsigned k = 0; k < 16; k++) {
        int bx = x + (k / 4) * 16, bz = z + (k % 4) * 16;
        if (calcite_v1_terrain_top_y(ctx, q->world, bx, bz, CALCITE_V1_HEIGHTMAP_WORLD_SURFACE, &y) !=
            CALCITE_V1_STATUS_PENDING)
            continue;
        missing++;
        if (!c.generation || waiting || full)
            continue;
        int rc = calcite_v1_terrain_request(ctx, q->world, bx, bz);
        if (rc == CALCITE_V1_STATUS_BUDGET_EXCEEDED)
            full = 1;
        else if (rc && rc != CALCITE_V1_STATUS_PENDING)
            return -1;
    }
    if (full) {
        short_order = q->order;
        short_until = tick + 10;
    } else if (short_order == q->order)
        short_until = 0;
    // Calcite before #1544 (22 Dec 2026) may never finish a chunk, while the section's others unload
    // and load again. So only a new low counts as progress. Time spent short of tickets does not count.
    if (missing < q->fewest) {
        q->fewest = missing;
        q->stalled = tick + STALL_LIMIT;
    } else if (waiting || full)
        q->stalled += tick - q->polled;
    q->polled = tick;
    q->missing = missing;
    // Without generation, sampling rejects a section with missing chunks.
    q->ready = !missing || !c.generation;
    return 0;
}

// Work is counted in thousands of WASM instructions. By default Calcite stops a call at 20 million
// and disables the plugin after a few such stops, so stay well below that.
#define SLICE_WORK 250
#define MAX_WORK 10000
#define READ_WORK 300
#define ENCODE_STEPS 40 // Encoder steps per unit of work
#define POLLS 12 // Waiting sections checked per tick. Each check makes up to 32 server calls.

// Every section sampled in a tick draws on the same allowance.
static struct { int64_t tick; unsigned work, polls; } left = {.tick = -1};

static void refill(Config c, int64_t tick) {
    if (left.tick == tick)
        return;
    left.tick = tick;
    left.polls = POLLS;
    left.work = c.slices * SLICE_WORK < MAX_WORK ? c.slices * SLICE_WORK : MAX_WORK;
}

static void spend(unsigned work) { left.work = work < left.work ? left.work - work : 0; }

static int sample_chunk(uint64_t ctx, Pending *q, Config c, int64_t tick) {
    Job *j = &q->job;
    int x = coordinate(j->pos >> 8) * 64, z = coordinate(j->pos >> 36) * 64;
    static unsigned first_beam;
    if (!reading) {
        int cx = x / 16 + (int)chunk / 4, cz = z / 16 + (int)chunk % 4;
        int32_t y;
        MARK("terrain lookup");
        int status =
            calcite_v1_terrain_top_y(ctx, q->world, cx * 16, cz * 16, CALCITE_V1_HEIGHTMAP_WORLD_SURFACE, &y);
        if (status == CALCITE_V1_STATUS_PENDING && c.generation) {
            return request_chunks(ctx, q, c, tick);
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
        uncovered = 256;
        reading = 1;
        spend(READ_WORK);
    }
    MARK("sample slices");
    while (layer >= 0 && left.work) {
        unsigned cost = slice(chunk);
        if (!cost)
            return -1;
        spend(cost);
    }
    if (layer < 0) {
        tint(chunk, first_beam);
        reading = 0;
        chunk++;
        return 1;
    }
    return 0;
}

static int progress(uint64_t ctx, Pending *q, Config c, int64_t tick, int64_t now) {
    while (!encoding) {
        if (!left.work)
            return 0;
        int result = sample_chunk(ctx, q, c, tick);
        if (result <= 0)
            return result;
        if (chunk == 16) {
            begin_encoding(q->job.pos, now);
            encoding = 1;
        }
    }
    if (!left.work)
        return 0;
    MARK("encoding");
    unsigned budget = left.work * ENCODE_STEPS;
    int result = encode_batch(q->job.pos, &budget);
    left.work = budget / ENCODE_STEPS;
    return result;
}

// Collisions only force a live read. Remember edits even after the byte cache wraps.
static uint32_t edited[256][8];

static int needs_live(uint64_t pos) {
    unsigned x = (pos >> 8) & 255, z = (pos >> 36) & 255;
    return edited[x][z / 32] & (1u << (z % 32));
}

static int file_op(uint64_t ctx, uint64_t pos, unsigned action, unsigned callback, uint64_t *op) {
    uint8_t path[23] = "baked/";
    for (unsigned k = 0; k < 16; k++)
        path[6 + k] = "0123456789abcdef"[(pos >> (60 - 4 * k)) & 15];
    unsigned size = action == CALCITE_V1_FILE_OP_WRITE ? saved : 0;
    return calcite_v1_async_file(ctx, action, path, 22, size ? dto : NULL, size, callback, op);
}

static void remove_file(uint64_t ctx, uint64_t pos) {
    uint64_t op;
    if (file_op(ctx, pos, CALCITE_V1_FILE_OP_DELETE, UINT32_MAX, &op))
        calcite_v1_log(ctx, CALCITE_V1_LOG_LEVEL_WARN, TEXT("Could not queue terrain cache invalidation"));
}

// File workers can finish an older write after a block edit has deleted the file.
static struct { uint64_t op, pos; } writes[8];

static void save_file(uint64_t ctx, uint64_t pos) {
    if (beams.n || saved > FILE_LIMIT || needs_live(pos))
        return;
    for (unsigned i = 0; i < 8; i++) {
        if (writes[i].op)
            continue;
        uint64_t op;
        if (!file_op(ctx, pos, CALCITE_V1_FILE_OP_WRITE, JOBS + i, &op)) {
            writes[i].pos = pos;
            writes[i].op = op;
        }
        return;
    }
}

static int lookup(uint64_t ctx, Pending *q, unsigned i, int64_t tick) {
    static int64_t last = -1;
    static unsigned reads;
    if (last != tick) {
        reads = 0;
        last = tick;
    }
    if (reads >= 4)
        return 1;
    reads++;
    q->checked = 1;
    uint64_t op;
    if (file_op(ctx, q->job.pos, CALCITE_V1_FILE_OP_READ, i, &op))
        return 0;
    q->file = op;
    q->file_deadline = tick + 20;
    q->retry = tick + 12;
    return 1;
}

static Text file_result(uint64_t ctx, uint64_t op, uint8_t *result, unsigned cap) {
    // The host returns an unnamed NBT compound with an ok byte and a data byte array.
    static const uint8_t prefix[] = {10, 1, 0, 2, 'o', 'k', 1, 7, 0, 4, 'd', 'a', 't', 'a'};
    int size = calcite_v1_async_result(ctx, op, result, cap);
    if (size < 19 || size > (int)cap || result[size - 1] ||
        !equal((Text){result, sizeof prefix}, (Text){prefix, sizeof prefix}) ||
        read_be(result + 14, 4) != (unsigned)size - 19)
        return (Text){0};
    return (Text){result + 18, size - 19};
}

static void recover_tasks(uint64_t ctx, int64_t tick) {
    // A one-shot task can be consumed before its player binds or its callback runs.
    for (unsigned i = 0; i < JOBS; i++) {
        Job *waiting = &inbox[i].job;
        if (waiting->player && tick - inbox[i].sent > 8) {
            if (tick > inbox[i].expires) {
                reject(ctx, inbox[i].connection, waiting->future, 2);
                waiting->player = 0;
            } else {
                inbox[i].sent = tick;
                post(ctx, waiting);
            }
        }
        Pending *q = &queue[i];
        if (q->job.player && tick - q->last_run > (active == i ? 1 : 8)) {
            cancel_task(ctx, q);
            // A skipped callback leaves completed chunks intact. A partial write does not.
            if (active == i && sampling)
                active = JOBS;
            q->offset = 0;
            q->last_run = tick;
            if (schedule(ctx, i, 1, tick))
                finish(ctx, i);
        }
    }
}

#include "flight.h"

static void loaded(uint64_t ctx, unsigned i, unsigned n) {
    uint64_t op;
    if (n != 8 || calcite_v1_invocation_input(ctx, (uint8_t *)&op, 8) != 8 || !op)
        return;
    if (i >= JOBS) {
        unsigned w = i - JOBS;
        if (writes[w].op == op) {
            writes[w].op = 0;
            if (needs_live(writes[w].pos))
                remove_file(ctx, writes[w].pos);
        }
        return;
    }
    Pending *q = &queue[i];
    if (!q->job.player || q->file != op)
        return;
    q->file = 0;
    if (needs_live(q->job.pos))
        return;
    static uint8_t result[FILE_LIMIT + 19];
    Text payload = file_result(ctx, op, result, sizeof result);
    if (!valid_section(payload.p, payload.n))
        return;
    const uint8_t *data = payload.p;
    unsigned len = payload.n;
    int64_t now;
    uint64_t timestamp = read_be(data + len - 8, 8);
    if (read_be(data, 8) != q->job.pos || calcite_v1_server_now_millis(ctx, &now) ||
        !timestamp || timestamp > (uint64_t)now || read_be(data + len - 16, 8) != timestamp)
        return;
    for (unsigned k = 0; k < CACHE; k++)
        if (cache[k].world == q->world && cache[k].pos == q->job.pos && cache[k].len &&
            cache[k].time > (int64_t)timestamp)
            return;
    q->offset = 0;
    Entry *e = store(q->world, q->job.pos, data, len, timestamp, 0, NULL);
    e->cached_at = now;
    q->version = e->version;
}

static int still_waiting(uint64_t ctx, unsigned i, int64_t tick) {
    Pending *q = &queue[i];
    uint64_t conn;
    if (!calcite_v1_player_connection(ctx, q->job.player, &conn)) {
        if (tick <= q->deadline)
            return 1;
        if (q->job.type == REQUEST)
            reject(ctx, conn, q->job.future, 2);
    }
    finish(ctx, i);
    return 0;
}

// Line up the oldest ready section behind the active one, so it can use what is left of the tick.
static void wake(uint64_t ctx, int64_t tick) {
    unsigned next = JOBS;
    for (unsigned i = 0; i < JOBS; i++)
        if (i != active && queue[i].job.player && queue[i].ready &&
            (next == JOBS || queue[i].order < queue[next].order))
            next = i;
    if (next != JOBS && queue[next].due > tick + 1)
        schedule(ctx, next, 1, tick);
}

static int current(unsigned i, const Job *j) {
    const Job *own = &queue[i].job;
    return own->player && own->player == j->player && own->future == j->future && own->pos == j->pos;
}

static void step(uint64_t ctx, unsigned i, const Job *j, int64_t tick) {
    Pending *q = &queue[i];
    if (!current(i, j))
        return;
    q->last_run = tick;
    int64_t now;
    uint64_t conn;
    if (calcite_v1_player_connection(ctx, j->player, &conn)) {
        finish(ctx, i);
        return;
    }
    // The beat can move the next step past the time this task was set for.
    if (q->due > tick) {
        if (schedule(ctx, i, q->due - tick, tick))
            goto failed;
        return;
    }
    Config c = config(ctx);
    if (tick > q->deadline || calcite_v1_server_now_millis(ctx, &now) ||
        !eligible(ctx, j->player, q->world, j->pos, c.radius))
        goto failed;

    int disk = disk_enabled(c, j);
    if (active != i) {
        for (unsigned k = 0; k < CACHE; k++) {
            Entry *e = &cache[k];
            if (e->world == q->world && e->pos == j->pos && e->mask == c.mask && e->len &&
                (q->version == e->version || now - e->cached_at < c.ttl * 1000)) {
                if (deliver(ctx, conn, q, e, tick))
                    finish(ctx, i);
                else if (schedule(ctx, i, 1, tick))
                    goto failed;
                return;
            }
        }
        if (q->file && tick >= q->file_deadline)
            q->file = 0;
        // A queued miss can become a disk hit while another section is sampled.
        int retry = c.flight && q->retry && tick >= q->retry;
        if (q->file || ((!q->checked || retry) && disk && j->type == REQUEST &&
                        !needs_live(j->pos) && lookup(ctx, q, i, tick))) {
            if (schedule(ctx, i, 1, tick))
                goto failed;
            return;
        }
        refill(c, tick);
        if (!left.polls) {
            if (schedule(ctx, i, 1, tick))
                goto failed;
            return;
        }
        left.polls--;
        if (request_chunks(ctx, q, c, tick) < 0 || tick > q->stalled)
            goto failed;
        // Start the oldest ready section. One that still generates must not hold up the rest.
        int wait = !q->ready || (active != JOBS && still_waiting(ctx, active, tick));
        for (unsigned k = 0; !wait && k < JOBS; k++)
            wait = queue[k].job.player && (queue[k].ready || queue[k].missing == UNCHECKED) &&
                   queue[k].order < q->order && still_waiting(ctx, k, tick);
        if (wait) {
            if (schedule(ctx, i, 5, tick))
                goto failed;
            if (active == JOBS)
                wake(ctx, tick);
            return;
        }
        surface_only = c.mask;
        sampling = 1;
        active = i;
        if (!q->started)
            q->deadline = tick + 600;
        q->started = 1;
        q->ready = 0;
        chunk = reading = encoding = count = dirty = beams.n = 0;
        memset(slots, 0, sizeof slots);
        for (unsigned k = 0; k < 4096; k++)
            columns[k].n = 0;
        sampling = 0;
    }
    if (surface_only != (int)c.mask)
        goto failed;
    refill(c, tick);
    if (left.work) {
        MARK("progress");
        sampling = 1;
        int result = progress(ctx, q, c, tick, now);
        if (result < 0) {
            MARK("failed");
            goto failed;
        }
        if (result && dirty) {
            active = JOBS;
            if (!schedule(ctx, i, 1, tick))
                return;
            goto failed;
        }
        if (result) {
            MARK("delivery");
            if (disk && q->checked)
                save_file(ctx, j->pos);
            Entry *e = store(q->world, j->pos, dto, saved, created, surface_only, &beams);
            active = JOBS;
            if (deliver(ctx, conn, q, e, tick))
                finish(ctx, i);
            else if (schedule(ctx, i, 1, tick))
                goto failed;
            wake(ctx, tick);
            return;
        }
        sampling = 0;
    }
    if (!schedule(ctx, i, 1, tick)) {
        wake(ctx, tick);
        return;
    }
failed:
    if (j->type == REQUEST)
        reject(ctx, conn, j->future, 2);
    finish(ctx, i);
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

// Parses the event's fields into `tags`. The caller passes the result to `close_event`, unless it is null.
static Tag *open_event(uint64_t ctx, unsigned n) {
    static uint8_t input[65536];
    if (n > sizeof input || calcite_v1_event_cancelled(ctx) ||
        calcite_v1_invocation_input(ctx, input, n) != (int)n)
        return 0;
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
    return saved_tags;
}

static void close_event(Tag *saved_tags) {
    tags = saved_tags;
    capacity = 65536;
}

static void changed(uint64_t ctx, int64_t tick, unsigned n) {
    Tag *saved_tags = open_event(ctx, n);
    if (!saved_tags)
        return;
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
    close_event(saved_tags);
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
    Config c = config(ctx);
    uint8_t name[150];
    int len = c.baked ? calcite_v1_world_name(ctx, loc.world, name, sizeof name) : 0;
    if (len > 0 && IS(((Text){name, len}), "minecraft:overworld")) {
        if ((int64_t)(maxx - minx + 1) * (maxz - minz + 1) > 64) {
            memset(edited, 255, sizeof edited);
            calcite_v1_log(ctx, CALCITE_V1_LOG_LEVEL_WARN,
                           TEXT("Large block edit bypasses disk cache. Rebuild before restarting."));
        } else
            for (int x = minx; x <= maxx; x++)
                for (int z = minz; z <= maxz; z++) {
                    edited[x & 255][(z & 255) / 32] |= 1u << (z & 31);
                    uint64_t pos = 6 | ((uint64_t)(x & 0x0fffffff) << 8) |
                                   ((uint64_t)(z & 0x0fffffff) << 36);
                    remove_file(ctx, pos);
                }
    }
    int updates = c.updates;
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

static int resolve(uint64_t ctx, const Job *j, uint64_t *world) {
    uint8_t raw[150];
    for (unsigned i = 0; i < j->len; i++)
        raw[i] = j->level[i] == 'D' ? '.' : j->level[i] == 'S' ? '/' : j->level[i];
    return !calcite_v1_world_by_name(ctx, raw, j->len, world);
}

// Calcite skips tasks and messages in ticks that start late, which is most of them on a full server.
// It always delivers async results, in the scope of the player whose call asked. So while a world has
// sections to build, keep one read of a missing file going there and work through the queue as it
// returns. The allowance in `left` bounds this work as it does the tasks'.
static struct { uint64_t op, world, player; int64_t sent; } beats[BEATS];

// Needs a call in the player's own scope.
static void beat(uint64_t ctx, uint64_t player, uint64_t world, int64_t tick) {
    unsigned free = BEATS;
    for (unsigned k = 0; k < BEATS; k++) {
        int live = beats[k].op && tick - beats[k].sent < 40;
        if (live && beats[k].world == world)
            return;
        if (!live)
            free = k;
    }
    if (free == BEATS)
        return;
    uint64_t op;
    if (calcite_v1_async_file(ctx, CALCITE_V1_FILE_OP_READ, TEXT("beat"), NULL, 0, BEAT + free, &op))
        return;
    beats[free].op = op;
    beats[free].world = world;
    beats[free].player = player;
    beats[free].sent = tick;
}

// A server that is late from the start never runs the task or message that starts the first beat.
// It does run handlers for what a client sent, so a walking player can start one.
static void moved(uint64_t ctx, int64_t tick, unsigned n) {
    int waiting = 0;
    for (unsigned i = 0; i < JOBS && !waiting; i++)
        waiting = inbox[i].job.player || queue[i].job.player;
    if (!waiting)
        return;
    Tag *saved_tags = open_event(ctx, n);
    if (!saved_tags)
        return;
    Text field = bad ? (Text){0} : tags[FIELD(1, "player")].value;
    uint64_t player = field.n == 8 ? read_be(field.p, 8) : 0;
    close_event(saved_tags);
    CalciteV1Location loc;
    if (!player || calcite_v1_player_location(ctx, player, (uint8_t *)&loc, sizeof loc) != sizeof loc)
        return;
    for (unsigned i = 0; i < JOBS; i++) {
        uint64_t world;
        if ((queue[i].job.player && queue[i].world == loc.world) ||
            (inbox[i].job.player && resolve(ctx, &inbox[i].job, &world) && world == loc.world)) {
            beat(ctx, player, loc.world, tick);
            return;
        }
    }
}

static void accept(uint64_t ctx, unsigned slot, uint64_t world, int64_t tick) {
    Job j = inbox[slot].job;
    inbox[slot].job.player = 0;
    enqueue(ctx, &j, world, tick);
}

static void on_beat(uint64_t ctx, unsigned k, unsigned n, int64_t tick) {
    uint64_t op;
    if (n != 8 || calcite_v1_invocation_input(ctx, (uint8_t *)&op, 8) != 8 || !op || beats[k].op != op)
        return;
    beats[k].op = 0;
    uint64_t player = beats[k].player, world = beats[k].world;
    CalciteV1Location loc;
    // Once the player leaves, this call can't read chunks. The next task or message starts a new beat.
    if (calcite_v1_player_location(ctx, player, (uint8_t *)&loc, sizeof loc) != sizeof loc || loc.world != world)
        return;
    // An interrupted call can leave a half-written section.
    if (sampling)
        active = JOBS;
    sampling = 0;
    for (unsigned i = 0; i < JOBS; i++) {
        uint64_t target;
        if (inbox[i].job.player && resolve(ctx, &inbox[i].job, &target) && target == world)
            accept(ctx, i, world, tick);
    }
    refill(config(ctx), tick);
    uint8_t done[JOBS] = {0};
    for (;;) {
        unsigned next = JOBS;
        for (unsigned i = 0; i < JOBS; i++) {
            Pending *q = &queue[i];
            if (!q->job.player || q->world != world || done[i] || (q->due > tick && i != active && !(q->ready && left.work)))
                continue;
            if (next == JOBS || i == active || (next != active && q->order < queue[next].order))
                next = i;
        }
        if (next == JOBS)
            break;
        done[next] = 1;
        queue[next].due = tick;
        Job j = queue[next].job;
        step(ctx, next, &j, tick);
    }
    for (unsigned i = 0; i < JOBS; i++)
        if (queue[i].job.player && queue[i].world == world) {
            beat(ctx, player, world, tick);
            return;
        }
}

uint32_t calcite_v1_plugin_abi(void) { return CALCITE_V1_ABI_VERSION; }
int32_t calcite_v1_on_load(uint64_t ctx) {
    uint64_t sub;
    int rc = calcite_v1_config_write_default(ctx, TEXT(defaults));
    if (!rc)
        rc = calcite_v1_task_schedule(ctx, CALCITE_V1_TASK_OWNER_GLOBAL, 0, 1, 1, FLIGHT, NULL, 0, &sub);
    static const unsigned events[] = {CALCITE_V1_EVENT_BLOCK_BREAK, CALCITE_V1_EVENT_BLOCK_PLACE,
                                      CALCITE_V1_EVENT_PISTON_MOVE, CALCITE_V1_EVENT_FALLING_BLOCK_LAND,
                                      CALCITE_V1_EVENT_EXPLOSION};
    for (unsigned i = 0; !rc && i < sizeof events / sizeof events[0]; i++)
        rc = calcite_v1_event_subscribe(ctx, events[i], CALCITE_V1_PRIORITY_OBSERVE, &sub);
    // Before API 1.8 Calcite copied every mob in the world for each of these calls.
    uint32_t abi;
    if (!rc && !calcite_v1_abi_version(ctx, &abi) && abi >= 0x10008u)
        rc = calcite_v1_event_subscribe(ctx, CALCITE_V1_EVENT_PLAYER_MOVE_BLOCK, CALCITE_V1_PRIORITY_OBSERVE, &sub);
    if (!rc)
        rc = calcite_v1_channel_register(ctx, TEXT(channel), 1u << CALCITE_V1_PROTOCOL_STATE_PLAY);
    return rc;
}
int32_t calcite_v1_on_unload(uint64_t ctx) {
    (void)ctx;
    return 0;
}

int32_t ridgeline_call(uint64_t ctx, uint32_t kind, uint64_t target, uint32_t n) {
    int64_t tick;
    if (calcite_v1_server_tick(ctx, &tick))
        return 0;
    if (target == FLIGHT && kind == CALCITE_V1_CALL_KIND_TASK) {
        recover_tasks(ctx, tick);
        follow(ctx, tick);
        return 0;
    }
    if (target == FLIGHT && kind == CALCITE_V1_CALL_KIND_ASYNC) {
        read_plan(ctx, n);
        return 0;
    }
    if (kind == CALCITE_V1_CALL_KIND_ASYNC && target >= BEAT && target < BEAT + BEATS) {
        on_beat(ctx, target - BEAT, n, tick);
        return 0;
    }
    if (kind == CALCITE_V1_CALL_KIND_ASYNC && target < JOBS + 8) {
        loaded(ctx, target, n);
        return 0;
    }
    if (kind == CALCITE_V1_CALL_KIND_EVENT) {
        if (target == CALCITE_V1_EVENT_PLAYER_MOVE_BLOCK)
            moved(ctx, tick, n);
        else
            changed(ctx, tick, n);
        return 0;
    }
    if (kind == CALCITE_V1_CALL_KIND_MESSAGE && target != JOB) {
        uint8_t input[192];
        if (n <= sizeof input && calcite_v1_invocation_input(ctx, input, n) == (int)n)
            receive(ctx, input, n, tick);
        return 0;
    }
    Job j;
    if (n != sizeof j || calcite_v1_invocation_input(ctx, (uint8_t *)&j, n) != (int)n || j.len > 150 || j.sync > 1)
        return 0;
    if (kind == CALCITE_V1_CALL_KIND_TASK && target >= JOB && target < JOB + JOBS) {
        uint64_t world = queue[target - JOB].world;
        if (current(target - JOB, &j))
            queue[target - JOB].task = 0;
        step(ctx, target - JOB, &j, tick);
        refresh(ctx, tick);
        if (queue[target - JOB].job.player == j.player)
            beat(ctx, j.player, world, tick);
    } else if (kind == CALCITE_V1_CALL_KIND_MESSAGE && target == JOB) {
        unsigned slot = 0;
        if (j.type == REQUEST) {
            while (slot < JOBS && (inbox[slot].job.player != j.player || inbox[slot].job.receipt != j.receipt))
                slot++;
            if (slot == JOBS)
                return 0;
            j = inbox[slot].job;
        }
        uint64_t world = 0, conn;
        if (j.type == CANCEL || j.type == CLOSE)
            enqueue(ctx, &j, 0, tick);
        else if (j.type == REQUEST && resolve(ctx, &j, &world)) {
            accept(ctx, slot, world, tick);
            beat(ctx, j.player, world, tick);
        } else if (j.type == REQUEST) {
            inbox[slot].job.player = 0;
            if (!calcite_v1_player_connection(ctx, j.player, &conn))
                reject(ctx, conn, j.future, 2);
        }
    }
    return 0;
}
