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
#define JOBS 80
#define FILE_LIMIT (1u << 20)
// Task and callback IDs. JOB to JOB + JOBS are DH sections, VOXY to VOXY + SESSIONS are players.
#define REFRESH 0x52465348u
#define SERVE 0x4c535300u
#define LOADS 0x200u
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
#include "session.h"
#include "changes.h"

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

// Clients queue a section again after LIMITED or FAR_AWAY, and give it up after REJECTED.
enum { LIMITED, FAR_AWAY, REJECTED, SPLIT_UP, DISABLED, BOUNDS };

static void reject(uint64_t ctx, uint64_t conn, uint32_t future, unsigned reason) {
    static const struct {
        unsigned code;
        Text text;
    } reasons[] = {[LIMITED] = {0, {TEXT("Ridgeline request limit reached")}},
                   [FAR_AWAY] = {1, {TEXT("Outside Ridgeline range")}},
                   [REJECTED] = {2, {TEXT("Ridgeline could not read or deliver this section")}},
                   [SPLIT_UP] = {3, {TEXT("Request a detail 6 section")}},
                   [DISABLED] = {2, {TEXT("Operation is disabled in config.")}},
                   [BOUNDS] = {1, {TEXT("Section out of allowed bounds")}}};
    start(ERROR);
    put(future, 4);
    put(reasons[reason].code, 4);
    string(reasons[reason].text.p, reasons[reason].text.n);
    send(ctx, conn);
}

// An empty response tells the client that its copy is current.
static void current(uint64_t ctx, uint64_t conn, uint32_t future) {
    start(RESPONSE);
    put(future, 4);
    put(0, 1);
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

// The level name DH uses for its cache folder and in every section message.
static void level_key(Config c, const uint8_t *name, unsigned len) {
    unsigned prefix = c.prefix.n && c.prefix.n + 1 + len <= 150 ? c.prefix.n + 1 : 0;
    put(prefix + len, 2);
    if (prefix) {
        bytes(c.prefix.p, c.prefix.n);
        put('@', 1);
    }
    bytes(name, len);
    if (!overflow)
        normalize(packet + end - len, len);
}

static void send_config(uint64_t ctx, uint64_t conn, Session *s, Config c) {
    World *w = NULL;
    for (unsigned i = 0; s && s->world && i < 32; i++)
        if (worlds[i].id == s->world)
            w = &worlds[i];
    DhConfig v = dh_agreed(c, s, world_text(w));
    start(CONFIG);
    put(v.plan, 1);
    put(v.gen_distance, 4);
    put(v.center_x, 4);
    put(v.center_z, 4);
    put(v.bounds, 4);
    put(v.gen_rate, 4);
    put(v.updates, 1);
    put(v.update_distance, 4);
    put(v.sync, 1);
    put(v.sync_distance, 4);
    put(v.sync_rate, 4);
    put(v.bandwidth, 4);
    send(ctx, conn);
}

static void close_session(uint64_t ctx, Text reason) {
    start(CLOSE);
    string(reason.p, reason.n);
    send(ctx, CURRENT);
}

static int amount(const uint8_t *p) {
    int v = (int)read_be(p, 4);
    return v < 0 ? 0 : v;
}

static void receive(uint64_t ctx, const uint8_t *p, unsigned n, int64_t tick) {
    if (n < 4)
        return;
    Session *s = NULL;
    uint64_t player = 0;
    int known = !calcite_v1_connection_player(ctx, CURRENT, &player);
    if (known)
        s = session(player, 1, tick);
    if (s && s->dh == DH_CLOSED)
        return;
    if (read_be(p, 2) != 17) {
        // The client can't read more than this, but it reports the mismatch to the player.
        close_session(ctx, (Text){TEXT("Incompatible protocol version")});
        if (s)
            s->dh = DH_CLOSED;
        if (s)
            keep_session(ctx, s);
        return;
    }
    Config c = config(ctx);
    unsigned type = read_be(p + 2, 2);
    if (type == CONFIG && n == 43) {
        const uint8_t *v = p + 4;
        if (s && v[0] <= 3 && v[21] <= 1 && v[26] <= 1) {
            s->dh = DH_READY;
            s->client = (DhConfig){.plan = v[0],
                                   .gen_distance = amount(v + 1),
                                   .gen_rate = amount(v + 17),
                                   .updates = v[21],
                                   .update_distance = amount(v + 22),
                                   .sync = v[26],
                                   .sync_distance = amount(v + 27),
                                   .sync_rate = amount(v + 31),
                                   .bandwidth = amount(v + 35)};
            calcite_v1_player_connection(ctx, player, &s->conn);
            keep_session(ctx, s);
        }
        send_config(ctx, CURRENT, s, c);
    } else if (type == INIT && n >= 6 && read_be(p + 4, 2) == n - 6 && valid_level(p + 6, n - 6, 0)) {
        int64_t now;
        if (calcite_v1_server_now_millis(ctx, &now))
            return;
        start(LEVEL);
        string(p + 6, n - 6);
        string(c.server_key.p, c.server_key.n);
        level_key(c, p + 6, n - 6);
        put(now, 8);
        send(ctx, CURRENT);
    } else if ((type == REQUEST && n >= 19) || (type == CANCEL && n == 8) || type == CLOSE) {
        Job j = {.future = type == CLOSE ? 0 : read_be(p + 4, 4), .type = type};
        if (type == REQUEST) {
            unsigned len = read_be(p + 8, 2), skip = c.prefix.n ? c.prefix.n + 1 : 0;
            if (len > n - 19 || len <= skip || (skip && (p[10 + skip - 1] != '@' ||
                                                !equal((Text){p + 10, skip - 1}, c.prefix))))
                return;
            j.len = len - skip;
            if (!valid_level(p + 10 + skip, j.len, 1))
                return;
            unsigned sync = p[18 + len];
            if (sync > 1 || n != 19 + len + sync * 8)
                return;
            j.pos = read_be(p + 10 + len, 8);
            unsigned detail = j.pos & 255;
            if (detail < 6 || (detail > 6 && !sync) || detail > 24) {
                reject(ctx, CURRENT, j.future, detail > 6 ? SPLIT_UP : REJECTED);
                return;
            }
            j.sync = sync;
            if (sync)
                j.timestamp = read_be(p + 19 + len, 8);
            memcpy(j.level, p + 10 + skip, j.len);
        }
        if (!known)
            return;
        j.player = player;
        // A new session config on the same connection opens the session again.
        if (type == CLOSE && s) {
            s->dh = DH_NONE;
            keep_session(ctx, s);
        }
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
            reject(ctx, CURRENT, j.future, LIMITED);
            return;
        }
        if (calcite_v1_player_connection(ctx, j.player, &inbox[slot].connection)) {
            reject(ctx, CURRENT, j.future, FAR_AWAY);
            return;
        }
        j.receipt = ++receipt;
        inbox[slot].job = j;
        inbox[slot].sent = tick;
        inbox[slot].expires = tick + 600;
        if (post(ctx, &j)) {
            // A player on the way to another dimension is in no region.
            inbox[slot].job.player = 0;
            reject(ctx, CURRENT, j.future, FAR_AWAY);
        }
    }
}

#include "encode.h"
#include "lz4.h"
#include "column.h"
#include "zframe.h"

typedef struct {
    uint64_t world, pos;
    unsigned len;
    int64_t time, cached_at;
    Beams beams;
    unsigned base, mask;
    uint64_t version;
    uint8_t old; // The terrain changed since. Only a transfer that already began may still use it.
} Entry;
static Entry cache[CACHE];
static unsigned victim, head;
static uint8_t arena[ARENA];
static uint64_t revision;

// Entries share a circular buffer so small sections consume only their actual size.
static Entry *store(uint64_t world, uint64_t pos, const uint8_t *data, unsigned len,
                    int64_t timestamp, unsigned mask, const Beams *metadata) {
    if (head + len > ARENA)
        head = 0;
    for (unsigned i = 0; i < CACHE; i++) {
        Entry *entry = &cache[i];
        // A transfer that began with the previous copy finishes with it.
        if (entry->world == world && entry->pos == pos)
            entry->old = 1;
        if (entry->base < head + len && head < entry->base + entry->len)
            entry->len = 0;
    }
    Entry *e = &cache[victim++ % CACHE];
    memset(e, 0, sizeof *e);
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
    unsigned offset, started, prefetched, checked;
    int64_t deadline, file_deadline, retry, last_run;
} Pending;
static Pending queue[JOBS];
static uint64_t serial;
static unsigned active = JOBS, chunk;
static int64_t last_step = -1;
static int reading, encoding, packing, dirty, late;
static int64_t begun;
// An interrupted WASM call can leave persistent memory between two writes.
static volatile int sampling;
static uint32_t update_id;

// What the next instance has to know if this one is replaced after a fault.
typedef struct {
    unsigned limit;
    Job job;
} Work;
static int64_t raise_at, lost_until;

static void keep_work(uint64_t ctx, const Job *j) {
    Work w = {.limit = fuel_limit};
    if (j)
        w.job = *j;
    keep(ctx, CALCITE_V1_DATA_OWNER_GLOBAL, 0, (Text){TEXT("work")}, &w, sizeof w);
}

// DH waits without a timeout for every answer, so none may get lost with the plugin's memory. The
// client asks again after this one.
static void answer_lost(uint64_t ctx, const Job *j) {
    // The job that was being sampled may be both in the record and in a task that still runs.
    static uint64_t player;
    static uint32_t future;
    uint64_t conn;
    if (j->type != REQUEST || (j->player == player && j->future == future))
        return;
    player = j->player;
    future = j->future;
    if (!calcite_v1_player_connection(ctx, j->player, &conn))
        reject(ctx, conn, j->future, LIMITED);
}

static int after_fault(int64_t tick) { return !booted || tick < lost_until; }

// Runs on an instance's first tick, with the players online.
static void resume(uint64_t ctx, const CalciteV1PlayerInfo *online, unsigned n, int64_t tick) {
    Work w;
    if (kept(ctx, CALCITE_V1_DATA_OWNER_GLOBAL, 0, (Text){TEXT("work")}, &w, sizeof w)) {
        // The machine may be too slow or busy for the usual amount of work.
        fuel_limit = w.limit / 2 < 5000000 ? 5000000 : w.limit / 2;
        raise_at = tick + 6000;
        lost_until = tick + 40;
        answer_lost(ctx, &w.job);
        calcite_v1_log(ctx, CALCITE_V1_LOG_LEVEL_WARN,
                       TEXT("Calcite stopped a call. Working in smaller steps for the next 5 minutes"));
    }
    keep_work(ctx, NULL);
    for (unsigned i = 0; i < n; i++)
        resume_session(ctx, online[i].player, tick);
}

static int coordinate(uint64_t bits) { return (int)((bits & 0x0fffffff) ^ 0x08000000) - 0x08000000; }

// Blocks from the player to the nearest edge of a section, along the farther axis. Clients use the
// same rule, so a section they ask for is never out of range here.
static double distance(uint64_t pos, double px, double pz) {
    double x = __builtin_fabs(coordinate(pos >> 8) * 64.0 + 32 - px);
    double z = __builtin_fabs(coordinate(pos >> 36) * 64.0 + 32 - pz);
    return (x > z ? x : z) - 32;
}

static int in_world(uint64_t pos) {
    double x = coordinate(pos >> 8) * 64.0, z = coordinate(pos >> 36) * 64.0;
    return x >= -30000000 && x <= 30000000 - 64 && z >= -30000000 && z <= 30000000 - 64;
}

static int eligible(uint64_t ctx, uint64_t player, uint64_t world, uint64_t pos, unsigned radius) {
    CalciteV1Location loc;
    return calcite_v1_player_location(ctx, player, (uint8_t *)&loc, sizeof loc) == sizeof loc &&
           loc.world == world && in_world(pos) && distance(pos, loc.x, loc.z) < radius * 16.0 + 16;
}

static int deliver(uint64_t ctx, uint64_t conn, Pending *q, Entry *e, int64_t tick, Config c) {
    Job *j = &q->job;
    if (q->version != e->version) {
        q->offset = 0;
        q->version = e->version;
    }
    if (j->sync && j->timestamp && j->timestamp >= (uint64_t)e->time) {
        current(ctx, conn, j->future);
        return 1;
    }
    Session *s = session(j->player, 0, tick);
    unsigned limit = dh_agreed(c, s, (Text){0}).bandwidth;
    unsigned id = j->future;
    unsigned stop = q->offset + 524288;
    while (q->offset < e->len) {
        if (q->offset >= stop)
            return 0;
        unsigned offset = q->offset;
        unsigned n = e->len - offset, allowed = quota(s, DH, tick, limit, c);
        if (n > 131072)
            n = 131072;
        // Wait for a full piece, unless the player's limit is smaller than one.
        if (n > allowed) {
            if (!limit && !c.total_bandwidth)
                return 0;
            n = allowed;
        }
        if (!n)
            return 0;
        spend(s, DH, n);
        start(SPLIT);
        put(id, 4);
        put(n, 4);
        bytes(arena + e->base + offset, n);
        put(offset == 0, 1);
        if (send(ctx, conn)) {
            if (j->type == REQUEST)
                reject(ctx, conn, j->future, REJECTED);
            return 1;
        }
        q->offset += n;
    }
    if (j->type == UPDATE) {
        start(UPDATE);
        level_key(c, j->level, j->len);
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

// DH sends requests in bursts. Refill each player's two buckets every tick.
static int allow(uint64_t player, int64_t tick, unsigned rate, int sync) {
    if (!rate)
        return 0;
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

static int disk_enabled(Config c, Text level) {
    return c.baked && !c.mask && IS(level, "minecraft:overworld");
}

// Sections whose DH players need a fresh copy. `only` limits one to the player who asked.
typedef struct {
    uint64_t world, pos, only;
    int64_t due;
    unsigned next;
    uint8_t urgent;
} Stale;
static Stale stale[512];
static unsigned stale_count;

static void mark_stale(uint64_t world, uint64_t pos, uint64_t only, int64_t due, int urgent) {
    Stale *free = NULL;
    for (unsigned i = 0; i < 512; i++) {
        Stale *e = &stale[i];
        if (e->pos && e->world == world && e->pos == pos && e->only == only) {
            // Serve everyone again, also those already served for the last change.
            e->next = 0;
            e->urgent |= urgent;
            if (due < e->due)
                e->due = due;
            return;
        }
        if (!e->pos && !free)
            free = e;
    }
    if (!free)
        return; // A client still learns of the change from its timestamp when it reconnects.
    *free = (Stale){world, pos, only, due, 0, urgent};
    stale_count++;
}

// Clients also ask about coarse sections, which they build themselves from detail 6. Send them the
// detail 6 sections that changed since their timestamp.
static void sync_coarse(uint64_t ctx, uint64_t conn, Job *j, World *w, int64_t tick) {
    unsigned detail = j->pos & 255;
    int64_t size = 4ll << (detail - 6), x = coordinate(j->pos >> 8) * size, z = coordinate(j->pos >> 36) * size;
    int64_t since = j->timestamp / 1000;
    for (unsigned i = 0, left = 64; w && w->watched && i < STAMPS && left; i++) {
        Stamp *s = &stamps[i];
        if (!s->second || s->world != w->hash || s->second < since || s->x < x || s->x >= x + size ||
            s->z < z || s->z >= z + size)
            continue;
        uint64_t pos = 6 | ((uint64_t)((s->x >> 2) & 0x0fffffff) << 8) | ((uint64_t)((s->z >> 2) & 0x0fffffff) << 36);
        mark_stale(w->id, pos, j->player, tick, 0);
        left--;
    }
    current(ctx, conn, j->future);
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
        if (j->type == UPDATE && q->job.type == UPDATE && !q->started && q->world == world && q->job.pos == j->pos)
            return;
        if (q->job.type == REQUEST && q->job.sync == j->sync)
            owned++;
        if (q->job.future == j->future && q->job.type != UPDATE) {
            if (j->type == CANCEL) {
                calcite_v1_task_cancel(ctx, q->task);
                finish(i);
            }
            return;
        }
    }
    if (j->type == CLOSE || j->type == CANCEL)
        return;
    Config c = config(ctx);
    Text level = {j->level, j->len};
    DhConfig agreed = dh_agreed(c, session(j->player, 0, tick), level);
    unsigned detail = j->pos & 255;
    int request = j->type == REQUEST;
    if (request && !(j->sync ? agreed.sync : agreed.plan != 3)) {
        reject(ctx, conn, j->future, DISABLED);
        return;
    }
    if (detail == 6 && !eligible(ctx, j->player, world, j->pos, request ? c.radius : (unsigned)agreed.update_distance)) {
        if (request)
            reject(ctx, conn, j->future, FAR_AWAY);
        return;
    }
    if (request && !j->sync && agreed.bounds &&
        distance(j->pos, agreed.center_x * 16.0 + 8, agreed.center_z * 16.0 + 8) > agreed.bounds * 16.0) {
        reject(ctx, conn, j->future, BOUNDS);
        return;
    }
    unsigned rate = j->sync ? agreed.sync_rate : agreed.gen_rate;
    if (request && (owned >= rate || !allow(j->player, tick, rate, j->sync))) {
        reject(ctx, conn, j->future, LIMITED);
        return;
    }
    if (request && j->sync && j->timestamp) {
        World *w = world_of(ctx, world);
        if (detail > 6) {
            sync_coarse(ctx, conn, j, w, tick);
            return;
        }
        int same = 1;
        int x = coordinate(j->pos >> 8) * 4, z = coordinate(j->pos >> 36) * 4;
        for (unsigned k = 0; same && k < 16; k++)
            same = unchanged(w, x + k / 4, z + k % 4, j->timestamp / 1000);
        if (same) {
            current(ctx, conn, j->future);
            return;
        }
    } else if (detail > 6) {
        reject(ctx, conn, j->future, SPLIT_UP);
        return;
    }
    if (free_slot == JOBS) {
        if (request)
            reject(ctx, conn, j->future, LIMITED);
        return;
    }
    Pending *q = &queue[free_slot];
    q->job = *j;
    q->retry = q->file = q->checked = 0;
    q->started = q->prefetched = q->offset = q->version = 0;
    q->world = world;
    q->order = ++serial;
    q->last_run = tick;
    q->deadline = tick + JOBS * 600;
    if (schedule(ctx, free_slot, j->type == UPDATE ? 5 : 1)) {
        finish(free_slot);
        if (request)
            reject(ctx, conn, j->future, FAR_AWAY);
    }
}

static int request_chunks(uint64_t ctx, Pending *q, Config c, unsigned first) {
    int x = coordinate(q->job.pos >> 8) * 64, z = coordinate(q->job.pos >> 36) * 64;
    int32_t y;
    MARK("ticket request");
    unsigned ahead = 4 * ((c.slices + 23) / 24);
    for (unsigned k = first; k < 16 && k < first + ahead; k++) {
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

// Collisions only force a live read. Remember edits even after the byte cache wraps.
static uint32_t edited[256][8];

static int needs_live(uint64_t pos) {
    unsigned x = (pos >> 8) & 255, z = (pos >> 36) & 255;
    return edited[x][z / 32] & (1u << (z % 32));
}

static int file_op(uint64_t ctx, uint64_t pos, unsigned action, unsigned callback, uint64_t *op, int columns_file) {
    uint8_t path[28] = "baked/voxy/";
    unsigned at = columns_file ? 11 : 6;
    for (unsigned k = 0; k < 16; k++)
        path[at + k] = "0123456789abcdef"[(pos >> (60 - 4 * k)) & 15];
    unsigned size = action == CALCITE_V1_FILE_OP_WRITE ? saved : 0;
    return calcite_v1_async_file(ctx, action, path, at + 16, size ? dto : NULL, size, callback, op);
}

static void remove_file(uint64_t ctx, uint64_t pos, int columns_file) {
    uint64_t op;
    if (file_op(ctx, pos, CALCITE_V1_FILE_OP_DELETE, UINT32_MAX, &op, columns_file))
        calcite_v1_log(ctx, CALCITE_V1_LOG_LEVEL_WARN, TEXT("Could not queue terrain cache invalidation"));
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

#include "lss.h"

#define OUT_OF_REACH -2

static int sample_chunk(uint64_t ctx, Pending *q, Config c, unsigned *slices) {
    Job *j = &q->job;
    int x = coordinate(j->pos >> 8) * 64, z = coordinate(j->pos >> 36) * 64;
    static unsigned first_beam;
    if (!reading) {
        if (fuel_left(DH) < 3000000)
            return 0;
        int cx = x / 16 + (int)chunk / 4, cz = z / 16 + (int)chunk % 4;
        int32_t y;
        MARK("terrain lookup");
        int status =
            calcite_v1_terrain_top_y(ctx, q->world, cx * 16, cz * 16, CALCITE_V1_HEIGHTMAP_WORLD_SURFACE, &y);
        if (status == CALCITE_V1_STATUS_PENDING && c.generation) {
            return request_chunks(ctx, q, c, chunk);
        }
        if (status)
            return -1;
        uint64_t handle, buffer;
        MARK("chunk lookup");
        // Without whole_world, chunks far from the player can belong to another region for a while.
        if (calcite_v1_chunk_at(ctx, q->world, cx, cz, &handle))
            return OUT_OF_REACH;
        MARK("chunk snapshot");
        if (calcite_v1_chunk_nbt_read(ctx, handle, &buffer))
            return OUT_OF_REACH;
        MARK("scratch read");
        int n = calcite_v1_scratch_read(ctx, buffer, 0, sizeof snapshot, snapshot, sizeof snapshot);
        calcite_v1_scratch_free(ctx, buffer);
        Text level = {j->level, j->len};
        int sky = !IS(level, "minecraft:the_nether") && !IS(level, "minecraft:the_end");
        MARK("parse snapshot");
        if (n <= 0 || n >= (int)sizeof snapshot)
            return -1;
        burn(DH, 8 * n + 150000);
        if (!prepare(n, sky))
            return -1;
        share_column(ctx, q->world, cx, cz, c);
        first_beam = beams.n;
        if (!surface_only)
            collect_beacons(cx, cz);
        memset(covered, 0, sizeof covered);
        open = 256;
        reading = 1;
    }
    MARK("sample slices");
    for (; layer >= 0 && *slices && fuel_left(DH) >= 1000000; (*slices)--) {
        if (!slice(chunk))
            return -1;
        burn(DH, slice_cost);
    }
    if (layer < 0) {
        tint(chunk, first_beam);
        reading = 0;
        chunk++;
        return 1;
    }
    return 0;
}

static int progress(uint64_t ctx, Pending *q, Config c, int64_t tick) {
    unsigned scale = (c.slices + 23) / 24;
    unsigned left = fuel_left(DH);
    wanted[DH] = tick;
    if (packing) {
        MARK("packing");
        unsigned budget = lower(262144 * scale, left / 32), all = budget;
        if (budget < 65536)
            return 0;
        int result = pack_batch(&budget);
        burn(DH, 32 * (all - budget));
        return result;
    }
    if (encoding) {
        MARK("encoding");
        // The last batch also writes the fixed part and the block names.
        unsigned budget = left > 2000000 ? lower(110000 * scale, (left - 1500000) / 66) : 0, all = budget;
        if (!budget)
            return 0;
        int result = encode_batch(q->job.pos, &budget);
        burn(DH, 50 * (all - budget) + (result ? 1500000 : 0));
        if (result <= 0 || !c.compress)
            return result;
        begin_packing();
        packing = 1;
        return 0;
    }
    // Bound snapshot reads as well as slice work, even in short dimensions.
    unsigned slices = c.slices, reads = scale;
    while (reads-- && slices) {
        int result = sample_chunk(ctx, q, c, &slices);
        if (result <= 0)
            return result;
        if (chunk == 16) {
            // The oldest chunk decides what this copy may claim to contain.
            begin_encoding(q->job.pos, begun);
            encoding = 1;
            break;
        }
    }
    return 0;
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
        if (!file_op(ctx, pos, CALCITE_V1_FILE_OP_WRITE, JOBS + i, &op, 0)) {
            writes[i].pos = pos;
            writes[i].op = op;
        }
        return;
    }
}

static int lookup(uint64_t ctx, Pending *q, unsigned i, int64_t tick) {
    unsigned *left = file_budget(tick);
    if (!*left)
        return 1;
    --*left;
    q->checked = 1;
    uint64_t op;
    if (file_op(ctx, q->job.pos, CALCITE_V1_FILE_OP_READ, i, &op, 0))
        return 0;
    q->file = op;
    q->file_deadline = tick + 20;
    q->retry = tick + 12;
    return 1;
}

static void recover_tasks(uint64_t ctx, int64_t tick) {
    // A one-shot task can be consumed before its player binds or its callback runs.
    for (unsigned i = 0; i < JOBS; i++) {
        Job *waiting = &inbox[i].job;
        if (waiting->player && tick - inbox[i].sent > 8) {
            if (tick > inbox[i].expires) {
                reject(ctx, inbox[i].connection, waiting->future, LIMITED);
                waiting->player = 0;
            } else {
                inbox[i].sent = tick;
                post(ctx, waiting);
            }
        }
        Pending *q = &queue[i];
        if (q->job.player && tick - q->last_run > (active == i ? 1 : 8)) {
            calcite_v1_task_cancel(ctx, q->task);
            // A skipped callback leaves completed chunks intact. A partial write does not.
            if (active == i && sampling)
                active = JOBS;
            q->offset = 0;
            q->last_run = tick;
            if (schedule(ctx, i, 1))
                finish(i);
        }
    }
}

#include "flight.h"
#include "players.h"

static void loaded(uint64_t ctx, unsigned i, unsigned n) {
    uint64_t op;
    if (n != 8 || calcite_v1_invocation_input(ctx, (uint8_t *)&op, 8) != 8 || !op)
        return;
    if (i >= JOBS) {
        unsigned w = i - JOBS;
        if (writes[w].op == op) {
            writes[w].op = 0;
            if (needs_live(writes[w].pos))
                remove_file(ctx, writes[w].pos, 0);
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
        if (cache[k].world == q->world && cache[k].pos == q->job.pos && cache[k].len && !cache[k].old &&
            cache[k].time > (int64_t)timestamp)
            return;
    World *w = world_of(ctx, q->world);
    int x = coordinate(q->job.pos >> 8) * 4, z = coordinate(q->job.pos >> 36) * 4;
    for (unsigned k = 0; k < 16; k++)
        if (known_change(w, x + k / 4, z + k % 4, timestamp / 1000))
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
            reject(ctx, conn, q->job.future, LIMITED);
    }
    finish(i);
    return 0;
}

// Under a bandwidth limit a player's sections go out one after another, so the first arrives early.
static int behind(Pending *q, Config c, Text level, int64_t tick) {
    if (!dh_agreed(c, session(q->job.player, 0, tick), level).bandwidth)
        return 0;
    for (unsigned k = 0; k < JOBS; k++)
        if (queue[k].job.player == q->job.player && queue[k].version && queue[k].order < q->order)
            return 1;
    return 0;
}

// Whether a job leaves the sampler to others: it is being sent already, or its player still has
// three sections on the way.
static int held_back(unsigned i, int64_t tick) {
    static uint8_t held[JOBS];
    static int64_t last = -1;
    if (tick != last) {
        last = tick;
        for (unsigned k = 0; k < JOBS; k++) {
            unsigned sending = 0;
            for (unsigned m = 0; queue[k].job.player && m < JOBS; m++)
                sending += queue[m].version && queue[m].job.player == queue[k].job.player;
            held[k] = sending > 2;
        }
    }
    return held[i] || queue[i].version;
}

static void step(uint64_t ctx, unsigned i, Job *j, int64_t tick) {
    Pending *q = &queue[i];
    if (!q->job.player || q->job.player != j->player || q->job.future != j->future || q->job.pos != j->pos) {
        if (after_fault(tick))
            answer_lost(ctx, j);
        return;
    }
    q->last_run = tick;
    int64_t now;
    uint64_t conn;
    if (calcite_v1_player_connection(ctx, j->player, &conn)) {
        finish(i);
        return;
    }
    Config c = config(ctx);
    unsigned reason = REJECTED;
    if (!eligible(ctx, j->player, q->world, j->pos, c.radius)) {
        // The player moved on while the section waited.
        reason = FAR_AWAY;
        goto failed;
    }
    if (tick > q->deadline || calcite_v1_server_now_millis(ctx, &now)) {
        reason = LIMITED;
        goto failed;
    }

    int disk = disk_enabled(c, (Text){j->level, j->len});
    if (active != i) {
        Entry *ready = NULL;
        for (unsigned k = 0; k < CACHE; k++) {
            Entry *e = &cache[k];
            if (e->world != q->world || e->pos != j->pos || e->mask != c.mask || !e->len)
                continue;
            if (q->version == e->version) {
                ready = e;
                break;
            }
            if (!e->old && now - e->cached_at < c.ttl * 1000)
                ready = e;
        }
        if (q->version != (ready ? ready->version : 0)) {
            q->version = ready ? ready->version : 0;
            q->offset = 0;
        }
        if (ready) {
            if (!behind(q, c, (Text){j->level, j->len}, tick) && deliver(ctx, conn, q, ready, tick, c))
                finish(i);
            else if (schedule(ctx, i, 1))
                goto failed;
            return;
        }
        if (q->file && tick >= q->file_deadline)
            q->file = 0;
        // A queued miss can become a disk hit while another section is sampled.
        int retry = c.flight && q->retry && tick >= q->retry;
        if (q->file || ((!q->checked || retry) && disk && j->type == REQUEST &&
                        !needs_live(j->pos) && lookup(ctx, q, i, tick))) {
            if (schedule(ctx, i, 1))
                goto failed;
            return;
        }
        if (active != JOBS && still_waiting(ctx, active, tick)) {
            // Start loading once while the older section is still being sampled.
            if (c.generation && c.slices > 24 && !q->prefetched) {
                q->prefetched = 1;
                if (request_chunks(ctx, q, c, 0) < 0)
                    goto failed;
            }
            if (!schedule(ctx, i, c.slices > 24 ? 1 : 5))
                return;
            goto failed;
        }
        if (held_back(i, tick)) {
            if (!schedule(ctx, i, 5))
                return;
            goto failed;
        }
        // A newly arrived request must not jump ahead of a sleeping retry.
        for (unsigned k = 0; k < JOBS; k++) {
            if (!queue[k].job.player || queue[k].order >= q->order || held_back(k, tick))
                continue;
            if (!still_waiting(ctx, k, tick))
                continue;
            if (!schedule(ctx, i, 2))
                return;
            goto failed;
        }
        surface_only = c.mask;
        sampling = 1;
        active = i;
        if (!q->started)
            q->deadline = tick + 600;
        q->started = 1;
        chunk = reading = encoding = packing = count = dirty = late = beams.n = 0;
        begun = now;
        memset(slots, 0, sizeof slots);
        for (unsigned k = 0; k < 4096; k++)
            columns[k].n = 0;
        sampling = 0;
        // Clearing the tables is work enough for this call. Let its chunks load meanwhile.
        last_step = tick;
        keep_work(ctx, j);
        if (c.generation && !q->prefetched && request_chunks(ctx, q, c, 0) < 0)
            goto failed;
    }
    if (surface_only != (int)c.mask)
        goto failed;
    if (tick != last_step) {
        last_step = tick;
        MARK("progress");
        sampling = 1;
        int result = progress(ctx, q, c, tick);
        if (result < 0) {
            MARK("failed");
            if (result == OUT_OF_REACH)
                reason = LIMITED;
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
            if (disk && q->checked)
                save_file(ctx, j->pos);
            Entry *e = store(q->world, j->pos, dto, saved, created, surface_only, &beams);
            active = JOBS;
            keep_work(ctx, NULL);
            if (late && c.updates)
                mark_stale(q->world, j->pos, 0, tick + c.update_seconds * 20, 0);
            q->version = e->version;
            q->offset = 0;
            if (!behind(q, c, (Text){j->level, j->len}, tick) && deliver(ctx, conn, q, e, tick, c))
                finish(i);
            else if (schedule(ctx, i, 1))
                goto failed;
            return;
        }
        sampling = 0;
    }
    if (!schedule(ctx, i, 1))
        return;
failed:
    if (j->type == REQUEST)
        reject(ctx, conn, j->future, reason);
    finish(i);
}

// Queue fresh copies for the players in range, a few at a time as slots open.
static void refresh(uint64_t ctx, int64_t tick) {
    if (!stale_count)
        return;
    unsigned free = 0, asked = 0, updating = 0;
    for (unsigned i = 0; i < JOBS; i++) {
        free += !queue[i].job.player;
        asked += queue[i].job.player && queue[i].job.type == REQUEST;
        updating += queue[i].job.player && queue[i].job.type == UPDATE;
    }
    if (free > 4)
        free = 4;
    Config c = config(ctx);
    // While clients still ask for terrain, growth, fluids and commands get one update every two
    // seconds, the oldest first. It goes ahead of the requests.
    static int64_t slipped = -40;
    Stale *oldest = NULL;
    for (unsigned k = 0; asked && !updating && tick - slipped >= 40 && k < 512; k++)
        if (stale[k].pos && !stale[k].urgent && tick >= stale[k].due && (!oldest || stale[k].due < oldest->due))
            oldest = &stale[k];
    for (unsigned k = 0; k < 512 && free; k++) {
        Stale *e = &stale[k];
        if (!e->pos || tick < e->due || (!e->urgent && asked && e != oldest))
            continue;
        World *w = world_of(ctx, e->world);
        for (; w && free && e->next < SESSIONS; e->next++) {
            Session *s = &sessions[e->next];
            if (!s->player || s->dh != DH_READY || (e->only && e->only != s->player) ||
                !dh_agreed(c, s, world_text(w)).updates)
                continue;
            unsigned busy = 0;
            while (busy < JOBS && (queue[busy].job.player != s->player || queue[busy].job.pos != e->pos ||
                                   queue[busy].world != e->world || !queue[busy].version))
                busy++;
            if (busy < JOBS) {
                // The previous copy is still on its way to this player.
                e->due = tick + 20;
                break;
            }
            Job j = {.type = UPDATE, .pos = e->pos, .player = s->player, .len = w->len,
                     .future = ++update_id | 0x80000000u};
            memcpy(j.level, w->name, w->len);
            enqueue(ctx, &j, e->world, tick);
            free--;
            if (e == oldest) {
                slipped = tick;
                // Every job has a different order, and those of requests start at 1.
                for (unsigned i = 0; i < JOBS; i++)
                    if (queue[i].job.player == s->player && queue[i].job.future == update_id)
                        queue[i].order = 0;
            }
        }
        if (!w || e->next == SESSIONS) {
            e->pos = 0;
            stale_count--;
        }
    }
}

// One chunk changed. Players' own edits are urgent. Growth, fluids and commands are batched.
static void touch(uint64_t ctx, World *w, int x, int z, int64_t tick, int urgent, Config c) {
    uint64_t pos = section_of(x, z);
    if (!in_world(pos))
        return;
    stamp(w, x, z, now_second(ctx));
    column_changed(w, x, z, tick + (urgent ? 20 : c.update_seconds * 20));
    if (active != JOBS && queue[active].world == w->id && queue[active].job.pos == pos) {
        // An endless source of small changes must not restart the section forever.
        if (urgent)
            dirty = 1;
        else
            late = 1;
    }
    if (c.baked && IS(world_text(w), "minecraft:overworld")) {
        static uint64_t removed[1024];
        uint64_t *last = &removed[mix(pos, pos >> 32, 1) % 1024];
        unsigned sx = (pos >> 8) & 255, sz = (pos >> 36) & 255;
        edited[sx][sz / 32] |= 1u << (sz % 32);
        if (urgent || *last != pos) {
            *last = pos;
            remove_file(ctx, pos, 0);
            if (c.voxy)
                remove_file(ctx, pos, 1);
        }
    }
    for (unsigned k = 0; k < CACHE; k++)
        if (cache[k].world == w->id && cache[k].pos == pos)
            cache[k].old = 1;
    if (!c.updates)
        return;
    for (unsigned i = 0; !urgent && i < JOBS; i++)
        if (queue[i].job.player && queue[i].job.type == UPDATE && !queue[i].started &&
            queue[i].world == w->id && queue[i].job.pos == pos)
            return; // The copy already on its way will include this.
    mark_stale(w->id, pos, 0, tick + (urgent ? 0 : c.update_seconds * 20), urgent);
}

// Reads every block change since the last tick, whatever made it.
static void read_changes(uint64_t ctx, int64_t tick, Config c) {
    static uint8_t page[(1u << 20) + 64];
    for (unsigned i = 0; i < 32; i++) {
        World *w = &worlds[i];
        if (!w->id || !w->watched)
            continue;
        int n = calcite_v1_world_changes_read(ctx, w->id, w->next, 4096, page, sizeof page);
        if (n == CALCITE_V1_STATUS_NOT_FOUND || n == CALCITE_V1_STATUS_STALE_HANDLE) {
            w->id = 0;
            continue;
        }
        if (n < 40 || n > (int)sizeof page)
            continue;
        int64_t head_[4];
        int32_t total;
        memcpy(head_, page, 32);
        memcpy(&total, page + 32, 4);
        if (head_[2]) {
            // Nobody knows what changed in the gap.
            w->floor = now_second(ctx);
            for (unsigned k = 0; k < CACHE; k++)
                if (cache[k].world == w->id)
                    cache[k].old = 1;
            for (unsigned k = 0; k < COLUMNS; k++)
                if (cached[k].world == w->id)
                    cached[k].len = 0;
        }
        struct {
            int32_t x, z;
        } last[8] = {0};
        unsigned known = 0, touched = 0;
        w->next = head_[0];
        for (int k = 0; k < total && 40 + 56 * (k + 1) <= n; k++) {
            int32_t at[3];
            memcpy(at, page + 40 + 56 * k + 8, 12);
            int x = at[0] >> 4, z = at[2] >> 4, seen_ = 0;
            for (unsigned m = 0; m < known && m < 8; m++)
                seen_ |= last[m].x == x && last[m].z == z;
            if (seen_)
                continue;
            if (touched++ == 256) {
                // Spread a large edit over several ticks.
                w->next = head_[1] + k;
                break;
            }
            last[known % 8].x = x;
            last[known++ % 8].z = z;
            touch(ctx, w, x, z, tick, 0, c);
        }
    }
}

// Parses an event's fields into their own table, so the chunk being sampled stays intact.
static int parse_event(uint64_t ctx, unsigned n) {
    static uint8_t input[65536];
    static Tag events[4096];
    if (n > sizeof input || calcite_v1_event_cancelled(ctx) || calcite_v1_invocation_input(ctx, input, n) != (int)n)
        return 0;
    tags = events;
    capacity = 4096;
    return root(input, n, 0);
}

static void end_event(void) {
    tags = chunk_tags;
    capacity = 65536;
}

static void player_event(uint64_t ctx, unsigned event, int64_t tick, unsigned n) {
    if (parse_event(ctx, n)) {
        Text player = tags[FIELD(1, "player")].value;
        Session *s = player.n == 8 ? session(read_be(player.p, 8), 1, tick) : NULL;
        if (s && event == CALCITE_V1_EVENT_PLAYER_ACTION)
            action(s, tags[FIELD(1, "action")].value);
        else if (s && event == CALCITE_V1_EVENT_PLAYER_EQUIPMENT_CHANGED)
            gear_changed(s, FIELD(1, "after"));
    }
    end_event();
}

static void changed(uint64_t ctx, int64_t tick, unsigned n) {
    // One entry per chunk. An event that spans more chunks than this doesn't exist in vanilla.
    static struct {
        int32_t x, z;
    } spots[1024];
    unsigned count = 0;
    Text player = {0}, world = {0};
    if (parse_event(ctx, n)) {
        player = tags[FIELD(1, "player")].value;
        world = tags[FIELD(1, "world")].value;
        unsigned list = FIELD(1, "blocks");
        // Include both ends of a piston movement, even across a section boundary.
        int pad = list && FIELD(1, "extending") ? 1 : 0;
        for (unsigned pass = 0; pass < 2; pass++) {
            unsigned i = pass ? list + 1 : FIELD(1, "pos");
            unsigned stop = pass ? tags[list].next : i + 1;
            for (; i && i < stop && (pass == 0 || list); i = tags[i].next) {
                Text pos = tags[i].value;
                if (pos.n != 12)
                    continue;
                int x = (int)read_be(pos.p, 4), z = (int)read_be(pos.p + 8, 4);
                if (x < -30000000 || x > 30000000 || z < -30000000 || z > 30000000)
                    continue;
                for (int cx = (x - pad) >> 4; cx <= (x + pad) >> 4; cx++)
                    for (int cz = (z - pad) >> 4; cz <= (z + pad) >> 4; cz++) {
                        unsigned k = 0;
                        while (k < count && (spots[k].x != cx || spots[k].z != cz))
                            k++;
                        if (k == count && count < 1024) {
                            spots[count].x = cx;
                            spots[count++].z = cz;
                        }
                    }
            }
        }
    }
    end_event();
    if (!count)
        return;
    CalciteV1Location loc;
    if (world.n == 8)
        loc.world = read_be(world.p, 8);
    else if (player.n != 8 ||
             calcite_v1_player_location(ctx, read_be(player.p, 8), (uint8_t *)&loc, sizeof loc) != sizeof loc)
        return;
    World *w = world_of(ctx, loc.world);
    if (!w)
        return;
    Config c = config(ctx);
    for (unsigned i = 0; i < count; i++)
        touch(ctx, w, spots[i].x, spots[i].z, tick, 1, c);
    refresh(ctx, tick);
}

// Runs once per tick, outside any region.
static void tick_all(uint64_t ctx, int64_t tick) {
    static CalciteV1PlayerInfo online[SESSIONS];
    Config c = config(ctx);
    int size = calcite_v1_server_players(ctx, (uint8_t *)online, sizeof online);
    if (!booted) {
        boot(ctx);
        resume(ctx, online, size > 0 && size <= (int)sizeof online ? size / sizeof *online : 0, tick);
    }
    if (fuel_limit < FUEL && tick >= raise_at) {
        fuel_limit = fuel_limit * 2 < FUEL ? fuel_limit * 2 : FUEL;
        raise_at = tick + 6000;
        keep_work(ctx, NULL);
    }
    if (audited)
        read_changes(ctx, tick, c);
    for (unsigned i = 0; size > 0 && size <= (int)sizeof online && i < size / sizeof *online; i++) {
        Session *s = session(online[i].player, 0, tick);
        if (!s)
            continue;
        s->seen = tick;
        s->x = online[i].x;
        s->z = online[i].z;
        if (s->world != online[i].world) {
            s->world = online[i].world;
            s->roster_at = 0;
            world_of(ctx, s->world);
            // The generation center is given in the coordinates of the player's dimension.
            if (s->dh == DH_READY && c.bounds && s->conn)
                send_config(ctx, s->conn, s, c);
        }
    }
    voxy_players = plain_voxy = 0;
    uint64_t updater = 0;
    for (unsigned i = 0; i < SESSIONS; i++) {
        Session *s = &sessions[i];
        if (!s->player)
            continue;
        if (tick - s->seen > 100 && size >= 0 && size <= (int)sizeof online) {
            if (s->task)
                calcite_v1_task_cancel(ctx, s->task);
            s->player = 0;
            for (unsigned k = 0; k < SESSIONS; k++)
                memset(&seen[k][i], 0, sizeof seen[k][i]);
            continue;
        }
        if (s->dh == DH_READY)
            updater = s->player;
        if (!s->voxy)
            continue;
        s->rank = voxy_players++;
        plain_voxy |= !(s->caps & CAP_ZSTD);
        if (s->asked)
            send_summary(ctx, s);
        // A repeating task follows its player across worlds. Replace one that went missing.
        if (tick - s->served > 8) {
            if (s->task)
                calcite_v1_task_cancel(ctx, s->task);
            s->served = tick;
            if (calcite_v1_task_schedule(ctx, CALCITE_V1_TASK_OWNER_PLAYER, s->player, 1, 1, SERVE + i,
                                         (uint8_t *)&s->player, 8, &s->task))
                s->task = 0;
        }
    }
    broadcast_changes(ctx, c, tick);
    // Updates need a region call. Borrow one from any DH player when nothing else runs.
    static int64_t refreshed;
    uint64_t task;
    if (stale_count && updater && tick - refreshed >= 5) {
        refreshed = tick;
        calcite_v1_task_schedule(ctx, CALCITE_V1_TASK_OWNER_PLAYER, updater, 1, 0, REFRESH, NULL, 0, &task);
    }
}

uint32_t calcite_v1_plugin_abi(void) { return CALCITE_V1_ABI_VERSION; }
int32_t calcite_v1_on_load(uint64_t ctx) {
    uint64_t sub;
    int rc = calcite_v1_config_write_default(ctx, TEXT(defaults));
    Config c = config(ctx);
    if (!rc)
        rc = calcite_v1_task_schedule(ctx, CALCITE_V1_TASK_OWNER_GLOBAL, 0, 1, 1, FLIGHT, NULL, 0, &sub);
    static const unsigned events[] = {CALCITE_V1_EVENT_BLOCK_BREAK, CALCITE_V1_EVENT_BLOCK_PLACE,
                                      CALCITE_V1_EVENT_PISTON_MOVE, CALCITE_V1_EVENT_FALLING_BLOCK_LAND,
                                      CALCITE_V1_EVENT_EXPLOSION, CALCITE_V1_EVENT_SERVER_STOPPING,
                                      CALCITE_V1_EVENT_PLAYER_ACTION, CALCITE_V1_EVENT_PLAYER_EQUIPMENT_CHANGED};
    // Only far players need the last two.
    for (unsigned i = 0; !rc && i < (c.voxy && c.far ? 8 : 6); i++)
        rc = calcite_v1_event_subscribe(ctx, events[i], CALCITE_V1_PRIORITY_OBSERVE, &sub);
    if (!rc && c.dh)
        rc = calcite_v1_channel_register(ctx, TEXT(channel), 1u << CALCITE_V1_PROTOCOL_STATE_PLAY);
    static const Text lss[] = {LSS("handshake_c2s"), LSS("client_info"), LSS("batch_chunk_req"),
                               LSS("region_summary_req"), LSS("far_player_prefs"), LSS("session_config"),
                               LSS("voxel_column"), LSS("batch_response"), LSS("dirty_columns"),
                               LSS("region_summary"), LSS("col_stamps"), LSS("far_player_roster"),
                               LSS("far_player_updates")};
    for (unsigned i = 0; !rc && c.voxy && i < sizeof lss / sizeof *lss; i++)
        rc = calcite_v1_channel_register(ctx, lss[i].p, lss[i].n, 1u << CALCITE_V1_PROTOCOL_STATE_PLAY);
    return rc;
}
int32_t calcite_v1_on_unload(uint64_t ctx) {
    // A reload drops these requests.
    for (unsigned i = 0; i < JOBS; i++) {
        if (inbox[i].job.player)
            answer_lost(ctx, &inbox[i].job);
        if (queue[i].job.player)
            answer_lost(ctx, &queue[i].job);
    }
    save_stamps(ctx, 1);
    calcite_v1_data_remove(ctx, CALCITE_V1_DATA_OWNER_GLOBAL, 0, CALCITE_V1_LIFETIME_SESSION, TEXT("work"));
    return 0;
}

static int resolve(uint64_t ctx, Job *j, uint64_t *world) {
    uint8_t raw[150];
    for (unsigned i = 0; i < j->len; i++)
        raw[i] = j->level[i] == 'D' ? '.' : j->level[i] == 'S' ? '/' : j->level[i];
    return !calcite_v1_world_by_name(ctx, raw, j->len, world);
}

// A client that sends hundreds of messages in one tick must not use up everyone's instructions.
static int flooding(uint64_t ctx, int64_t tick) {
    static struct {
        uint64_t player;
        int64_t tick;
        unsigned count;
    } senders[256];
    uint64_t player;
    if (calcite_v1_connection_player(ctx, CURRENT, &player))
        return 0;
    unsigned slot = mix(player, player >> 32, 2) % 256;
    if (senders[slot].player != player || senders[slot].tick != tick) {
        senders[slot].player = player;
        senders[slot].tick = tick;
        senders[slot].count = 0;
    }
    return ++senders[slot].count > 128;
}

static void from_client(uint64_t ctx, unsigned n, int64_t tick) {
    // The largest message is a full column request.
    static uint8_t input[3 + WANTS * 16];
    uint8_t name[64];
    if (n > sizeof input || flooding(ctx, tick) || calcite_v1_invocation_input(ctx, input, n) != (int)n)
        return;
    int len = calcite_v1_custom_payload_channel(ctx, name, sizeof name);
    if (len <= 0 || len > (int)sizeof name)
        return;
    if (IS(((Text){name, len}), "distant_horizons:msg"))
        receive(ctx, input, n, tick);
    else
        lss_receive(ctx, (Text){name, len}, input, n, tick);
}

int32_t ridgeline_call(uint64_t ctx, uint32_t kind, uint64_t target, uint32_t n) {
    int64_t tick;
    // An interrupted call may have left the parser on another table.
    end_event();
    if (calcite_v1_server_tick(ctx, &tick))
        return 0;
    fuel_at(tick);
    if (kind == CALCITE_V1_CALL_KIND_TASK && target == FLIGHT) {
        tick_all(ctx, tick);
        recover_tasks(ctx, tick);
        follow(ctx, tick);
        return 0;
    }
    if (kind == CALCITE_V1_CALL_KIND_TASK && target == REFRESH) {
        refresh(ctx, tick);
        return 0;
    }
    if (kind == CALCITE_V1_CALL_KIND_TASK && target >= SERVE && target < SERVE + SESSIONS) {
        Session *s = &sessions[target - SERVE];
        uint64_t player;
        if (n == 8 && calcite_v1_invocation_input(ctx, (uint8_t *)&player, 8) == 8 && player == s->player && s->voxy) {
            Config c = config(ctx);
            s->served = tick;
            serve(ctx, s, tick, c);
            far_players(ctx, s, tick, c);
        }
        return 0;
    }
    if (kind == CALCITE_V1_CALL_KIND_ASYNC) {
        if (target == FLIGHT)
            read_plan(ctx, n);
        else if (target < JOBS + 8)
            loaded(ctx, target, n);
        else if (target >= LOADS && target < LOADS + LOADING)
            columns_loaded(ctx, target - LOADS, n, tick);
        return 0;
    }
    if (kind == CALCITE_V1_CALL_KIND_EVENT) {
        if (target == CALCITE_V1_EVENT_SERVER_STOPPING)
            save_stamps(ctx, 1);
        else if (target == CALCITE_V1_EVENT_PLAYER_ACTION || target == CALCITE_V1_EVENT_PLAYER_EQUIPMENT_CHANGED)
            player_event(ctx, target, tick, n);
        else
            changed(ctx, tick, n);
        return 0;
    }
    if (kind == CALCITE_V1_CALL_KIND_MESSAGE && target != JOB) {
        from_client(ctx, n, tick);
        return 0;
    }
    Job j;
    if (n != sizeof j || calcite_v1_invocation_input(ctx, (uint8_t *)&j, n) != (int)n || j.len > 150 || j.sync > 1)
        return 0;
    if (kind == CALCITE_V1_CALL_KIND_TASK && target >= JOB && target < JOB + JOBS) {
        step(ctx, target - JOB, &j, tick);
        refresh(ctx, tick);
    } else if (kind == CALCITE_V1_CALL_KIND_MESSAGE && target == JOB) {
        unsigned slot = 0;
        if (j.type == REQUEST) {
            while (slot < JOBS && (inbox[slot].job.player != j.player || inbox[slot].job.receipt != j.receipt))
                slot++;
            if (slot == JOBS) {
                if (after_fault(tick))
                    answer_lost(ctx, &j);
                return 0;
            }
            j = inbox[slot].job;
        }
        uint64_t world = 0;
        if (j.type == CANCEL || j.type == CLOSE || (j.type == REQUEST && resolve(ctx, &j, &world)))
            enqueue(ctx, &j, world, tick);
        else if (j.type == REQUEST) {
            uint64_t conn;
            if (!calcite_v1_player_connection(ctx, j.player, &conn))
                reject(ctx, conn, j.future, REJECTED);
        }
        if (j.type == REQUEST)
            inbox[slot].job.player = 0;
    }
    return 0;
}
