// The server side of LOD Server Support protocol 20. Voxy has no protocol of its own. LSS and its
// repackaged copy Voxy Server Side ask for chunk columns and hand them to Voxy on the client.
#define LSS_VERSION 20
#define LSS_DATA_VERSION 5141 // Minecraft 26.4.1
#define COLUMNS 1024
#define COLUMN_ARENA (16u << 20)
#define SENT_AGAIN 40 // Ticks before the same column may go to the same player again.

enum { CAP_COLUMNS = 1, CAP_ZSTD = 2, CAP_FAR = 4, CAP_POLICY = 8 };
enum { UP_TO_DATE = 1, NOT_GENERATED = 2 };
enum { FROM_CHUNK = 0, FROM_STORE = 3 };

#define LSS(name) (Text){TEXT("lss:" name)}

// Minecraft's reader rejects trailing bytes for most of these messages, so this one tracks both.
typedef struct {
    const uint8_t *p;
    unsigned n;
    int bad;
} In;

static uint64_t in_number(In *in, unsigned n) {
    if (in->bad || in->n < n) {
        in->bad = 1;
        return 0;
    }
    uint64_t v = n == 8 ? __builtin_bswap64(load(in->p)) : read_be(in->p, n);
    in->p += n;
    in->n -= n;
    return v;
}

static uint64_t in_varint(In *in, unsigned max) {
    uint64_t v = 0;
    for (unsigned i = 0; i < max; i++) {
        unsigned b = in_number(in, 1);
        v |= (uint64_t)(b & 127) << (7 * i);
        if (b < 128)
            return v;
    }
    in->bad = 1;
    return 0;
}

static int in_int(In *in) { return (int)(uint32_t)in_varint(in, 5); }

static int64_t in_zigzag(In *in) {
    uint64_t v = in_varint(in, 10);
    return (int64_t)(v >> 1) ^ -(int64_t)(v & 1);
}

static void varlong(uint64_t v) {
    for (; v >= 128; v >>= 7)
        put(v | 128, 1);
    put(v, 1);
}

static void zigzag(int64_t v) { varlong((uint64_t)v << 1 ^ (uint64_t)(v >> 63)); }

static void text(Text t) {
    varint(t.n);
    bytes(t.p, t.n);
}

static uint8_t message[COLUMN_LIMIT + 512];

static void begin(void) {
    packet = message;
    output_limit = sizeof message;
    end = overflow = 0;
}

static int send_on(uint64_t ctx, uint64_t conn, Text name) {
    return overflow ? -1 : calcite_v1_custom_payload_send(ctx, conn, name.p, name.n, packet, end);
}

typedef struct {
    uint64_t world;
    int32_t x, z;
    int64_t time, cached_at; // Seconds, then milliseconds.
    unsigned base, len, mask;
    uint8_t zstd, stored; // Whether it is a zstd frame, and whether it came from a prepared file.
} Cached;
static Cached cached[COLUMNS];
static uint8_t column_arena[COLUMN_ARENA];
static unsigned column_head, voxy_players, plain_voxy;

static Cached *cached_column(uint64_t world, int x, int z) {
    unsigned set = mix(world, x, z) % (COLUMNS / 4) * 4;
    for (unsigned i = set; i < set + 4; i++)
        if (cached[i].len && cached[i].world == world && cached[i].x == x && cached[i].z == z)
            return &cached[i];
    return NULL;
}

static Cached *keep_column(uint64_t world, int x, int z, const uint8_t *data, unsigned len, int64_t time,
                           int64_t now, unsigned mask, int zstd, int stored) {
    if (column_head + len > COLUMN_ARENA)
        column_head = 0;
    for (unsigned i = 0; i < COLUMNS; i++)
        if (cached[i].base < column_head + len && column_head < cached[i].base + cached[i].len)
            cached[i].len = 0;
    Cached *c = cached_column(world, x, z);
    if (!c) {
        // Take the free or oldest of four slots.
        Cached *set = c = &cached[mix(world, x, z) % (COLUMNS / 4) * 4];
        for (unsigned i = 1; i < 4 && c->len; i++)
            if (!set[i].len || set[i].cached_at < c->cached_at)
                c = &set[i];
    }
    memcpy(column_arena + column_head, data, len);
    *c = (Cached){world, x, z, time, now, column_head, len, mask, zstd, stored};
    column_head += len;
    return c;
}

// Encodes the chunk in `tags`, and compresses it unless a player online can't read that.
static Cached *encode_and_keep(uint64_t world, int x, int z, int64_t now, Config c) {
    unsigned n = encode_column(c.mask), packed = 0;
    if (c.compress && !plain_voxy && n > 512) {
        packed = zstd_frame(column_body, n, section_bytes, sizeof section_bytes);
        column_cost += 30 * n;
    }
    burn(VOXY, column_cost);
    if (!n)
        return NULL;
    return keep_column(world, x, z, packed ? section_bytes : column_body, packed ? packed : n, now / 1000, now, c.mask,
                       packed != 0, 0);
}

static int in_view(Session *s, uint64_t world, int x, int z, unsigned radius) {
    return s->world == world && __builtin_fabs(x * 16.0 + 8 - s->x) <= radius * 16.0 + 512 &&
           __builtin_fabs(z * 16.0 + 8 - s->z) <= radius * 16.0 + 512;
}

// The most one column may cost.
static unsigned column_fuel(Config c) { return c.mask ? lower(9000000, fuel_limit) : 4500000; }

// A chunk read for a DH section also serves the Voxy players around it. `tags` holds the chunk.
static void share_column(uint64_t ctx, uint64_t world, int x, int z, Config c) {
    int64_t now;
    int wanted = 0;
    for (unsigned i = 0; voxy_players && !wanted && i < SESSIONS; i++)
        wanted = sessions[i].player && sessions[i].voxy && in_view(&sessions[i], world, x, z, c.radius);
    if (!wanted || fuel_left(DH) < column_fuel(c) || cached_column(world, x, z) ||
        calcite_v1_server_now_millis(ctx, &now))
        return;
    encode_and_keep(world, x, z, now, c);
}

static Cached *read_column(uint64_t ctx, uint64_t world, int x, int z, Config c, int64_t now) {
    uint64_t handle, buffer;
    if (calcite_v1_chunk_at(ctx, world, x, z, &handle) || calcite_v1_chunk_nbt_read(ctx, handle, &buffer))
        return NULL;
    int n = calcite_v1_scratch_read(ctx, buffer, 0, sizeof column_snapshot, column_snapshot, sizeof column_snapshot);
    calcite_v1_scratch_free(ctx, buffer);
    if (n <= 0 || n >= (int)sizeof column_snapshot)
        return NULL;
    // The DH sampler may hold its own chunk across ticks.
    tags = column_tags;
    burn(VOXY, 8 * n);
    Cached *e = root(column_snapshot, n, 1) ? encode_and_keep(world, x, z, now, c) : NULL;
    tags = chunk_tags;
    return e;
}

// Prepared files hold the 16 columns of one DH section, each a zstd frame.
#define LOADING 16
static struct {
    uint64_t op, world, pos;
    int64_t deadline;
} loading[LOADING];
static struct {
    uint64_t pos;
    int64_t until;
} missing[256];

static unsigned *file_budget(int64_t tick) {
    static int64_t last = -1;
    static unsigned left;
    if (last != tick) {
        left = 4;
        last = tick;
    }
    return &left;
}

static uint64_t section_of(int x, int z) {
    return 6 | ((uint64_t)((x >> 2) & 0x0fffffff) << 8) | ((uint64_t)((z >> 2) & 0x0fffffff) << 36);
}

// Returns 1 while a prepared file may still answer for this chunk.
static int prepared(uint64_t ctx, uint64_t world, int x, int z, int64_t tick) {
    uint64_t pos = section_of(x, z);
    unsigned m = mix(pos, pos >> 32, 0) % 256;
    if (needs_live(pos) || (missing[m].pos == pos && tick < missing[m].until))
        return 0;
    int slot = -1;
    for (int i = 0; i < LOADING; i++) {
        if (loading[i].op && tick >= loading[i].deadline)
            loading[i].op = 0;
        if (!loading[i].op)
            slot = i;
        else if (loading[i].pos == pos && loading[i].world == world)
            return 1;
    }
    unsigned *left = file_budget(tick);
    if (slot < 0 || !*left)
        return 1;
    --*left;
    uint64_t op;
    if (file_op(ctx, pos, CALCITE_V1_FILE_OP_READ, LOADS + slot, &op, 1))
        return 0;
    loading[slot].op = op;
    loading[slot].world = world;
    loading[slot].pos = pos;
    loading[slot].deadline = tick + 40;
    return 1;
}

static void columns_loaded(uint64_t ctx, unsigned i, unsigned n, int64_t tick) {
    static uint8_t result[FILE_LIMIT + 19];
    uint64_t op;
    if (n != 8 || calcite_v1_invocation_input(ctx, (uint8_t *)&op, 8) != 8 || !op || loading[i].op != op)
        return;
    loading[i].op = 0;
    uint64_t pos = loading[i].pos, world = loading[i].world;
    unsigned m = mix(pos, pos >> 32, 0) % 256;
    // Read each file once per 10 s at most, whether it is missing, damaged or out of date.
    missing[m].pos = pos;
    missing[m].until = tick + 200;
    int64_t now;
    Text file = file_result(ctx, op, result, sizeof result);
    if (file.n < 80 || read_be(file.p, 8) != pos || calcite_v1_server_now_millis(ctx, &now) || needs_live(pos))
        return;
    int64_t time = read_be(file.p + 8, 8);
    if (time <= 0 || time > now)
        return;
    unsigned at = 16, n16 = 0;
    for (unsigned lens = 16; n16 < 16 && lens + 4 <= file.n; n16++) {
        unsigned len = read_be(file.p + lens, 4);
        if (len < 9 || len > file.n - lens - 4 || read_be(file.p + lens + 4, 4) != 0x28b52ffd)
            return;
        lens += 4 + len;
        at = lens;
    }
    if (n16 != 16 || at != file.n)
        return;
    World *w = world_of(ctx, world);
    int x = coordinate(pos >> 8) * 4, z = coordinate(pos >> 36) * 4;
    at = 16;
    for (unsigned k = 0; k < 16; k++) {
        unsigned len = read_be(file.p + at, 4);
        if (!known_change(w, x + k / 4, z + k % 4, time / 1000))
            keep_column(world, x + k / 4, z + k % 4, file.p + at + 4, len, time / 1000, now, 0, 1, 1);
        at += 4 + len;
    }
    missing[m].until = tick + 20;
}

static void send_session(uint64_t ctx, uint64_t conn, Session *s, Config c) {
    begin();
    varint(LSS_VERSION);
    put(c.voxy, 1);
    varint(c.radius);
    put(c.generation, 1);
    varint(LSS_DATA_VERSION);
    if (s->caps & CAP_POLICY)
        varint((c.maps ? 0 : 1) | (c.voxy ? 0 : 2) | (c.far && c.markers ? 0x30 : 0));
    send_on(ctx, conn, LSS("session_config"));
}

static int is_column_request(Text name) { return equal(name, LSS("batch_chunk_req")); }

static void lss_receive(uint64_t ctx, Text name, const uint8_t *p, unsigned n, int64_t tick) {
    In in = {p, n, 0};
    uint64_t player;
    if (calcite_v1_connection_player(ctx, CURRENT, &player))
        return;
    Session *s = session(player, 1, tick);
    if (!s)
        return;
    Config c = config(ctx);
    if (equal(name, LSS("handshake_c2s"))) {
        int version = in_int(&in), caps = in_int(&in);
        // LSS answers an unknown version with silence, and the client then stays off.
        if (in.bad || in.n || version != LSS_VERSION)
            return;
        s->caps = caps & 15;
        s->voxy = c.voxy && caps & CAP_COLUMNS;
        s->wants = s->voxy_world = s->summaries = s->asked = 0;
        s->roster_at = 0;
        memset(s->recent, 0, sizeof s->recent);
        calcite_v1_player_connection(ctx, player, &s->conn);
        send_session(ctx, CURRENT, s, c);
        keep_session(ctx, s);
    } else if (!c.voxy) {
        return;
    } else if (is_column_request(name)) {
        unsigned count = in_int(&in);
        if (in.bad || count > WANTS || in.n != count * 16)
            return;
        if (!s->voxy) {
            // Only a client that saw a session config sends this. Without the persistence capability
            // a fault erases its session. Send plain columns, which every client reads.
            s->voxy = 1;
            s->caps = CAP_COLUMNS;
            calcite_v1_player_connection(ctx, player, &s->conn);
        }
        // Each request replaces the previous one. An empty request cancels everything.
        for (unsigned i = 0; i < count; i++) {
            s->want[i].pos = in_number(&in, 8);
            s->want[i].time = in_number(&in, 8);
        }
        memset(s->done, 0, sizeof s->done);
        s->wants = count;
        s->next = 0;
    } else if (equal(name, LSS("region_summary_req"))) {
        unsigned version = in_number(&in, 1), len = in_int(&in);
        if (version != 1 || !len || len > 150 || len > in.n)
            return;
        uint32_t hash = 2166136261u;
        for (unsigned i = 0; i < len; i++)
            hash = (hash ^ in.p[i]) * 16777619u;
        in.p += len;
        in.n -= len;
        int64_t x = in_zigzag(&in), z = in_zigzag(&in);
        unsigned r = in_int(&in);
        if (in.bad || in.n || r > 65 || x < -2000000 || x > 2000000 || z < -2000000 || z > 2000000 || !s->voxy)
            return;
        s->ask_x = x;
        s->ask_z = z;
        s->ask_r = r;
        s->ask_world = hash;
        s->asked = 1;
        if (!s->summaries) {
            s->summaries = 1;
            keep_session(ctx, s);
        }
    } else if (equal(name, LSS("far_player_prefs"))) {
        unsigned view = in_number(&in, 1), max = in_int(&in), min = in_int(&in), share = in_number(&in, 1),
                 reach = in_int(&in);
        if (in.bad || in.n || max > 1 << 30 || min > 1 << 30 || reach > 1 << 30)
            return;
        s->prefs = 1;
        s->view = view != 0;
        s->share = share != 0;
        s->view_max = max;
        s->view_min = min;
        s->share_max = reach;
        s->roster_at = 0;
        keep_session(ctx, s);
    }
    // client_info names the client's data version. Identities are strings, so nothing depends on it.
}

// Tells a returning client when each 32x32 chunk region last changed. It skips every column it
// saved after that second, so a rejoin costs one message in place of thousands of requests.
static void send_summary(uint64_t ctx, Session *s) {
    static uint32_t tiles[131 * 131];
    World *w = NULL;
    s->asked = 0;
    for (unsigned i = 0; i < 32; i++)
        if (worlds[i].id && worlds[i].hash == s->ask_world)
            w = &worlds[i];
    if (!w)
        return;
    int r = s->ask_r, side = 2 * r + 1;
    memset(tiles, 0, side * side * sizeof *tiles);
    for (unsigned i = 0; w->watched && i < STAMPS; i++) {
        Stamp *e = &stamps[i];
        int x = (e->x >> 5) - s->ask_x + r, z = (e->z >> 5) - s->ask_z + r;
        if (e->second && e->world == w->hash && x >= 0 && x < side && z >= 0 && z < side &&
            tiles[z * side + x] < e->second)
            tiles[z * side + x] = e->second;
    }
    begin();
    put(1, 1);
    text(world_text(w));
    zigzag(s->ask_x);
    zigzag(s->ask_z);
    varint(r);
    int64_t last = 0;
    for (int i = 0; i < side * side; i++) {
        // -1 vouches for nothing. A region without a recorded change is as old as the record.
        int64_t v = tiles[i] > w->floor ? tiles[i] : w->floor;
        if (!w->watched)
            v = -1;
        zigzag(v - last);
        last = v;
    }
    send_on(ctx, s->conn, LSS("region_summary"));
}

// Changed columns wait here for the next broadcast.
static struct {
    uint32_t world;
    int32_t x, z;
} changed_columns[8192];
static unsigned changed_n;
static int64_t broadcast_at;

static void column_changed(World *w, int x, int z, int64_t due) {
    Cached *c = cached_column(w->id, x, z);
    if (c)
        c->len = 0;
    if (!voxy_players || changed_n > 8000)
        return;
    if (!changed_n || due < broadcast_at)
        broadcast_at = due;
    unsigned slot = mix(w->hash, x, z) % 8192;
    // Broadcasts start before the table is full, so a free slot is always near.
    for (; changed_columns[slot].world; slot = (slot + 1) % 8192)
        if (changed_columns[slot].world == w->hash && changed_columns[slot].x == x && changed_columns[slot].z == z)
            return;
    changed_columns[slot].world = w->hash;
    changed_columns[slot].x = x;
    changed_columns[slot].z = z;
    changed_n++;
}

static void broadcast_changes(uint64_t ctx, Config c, int64_t tick) {
    static struct {
        uint32_t world;
        int32_t x, z;
    } batch[8192];
    static unsigned batch_n, next = SESSIONS;
    if (next == SESSIONS) {
        if (!changed_n || (tick < broadcast_at && changed_n < 4096))
            return;
        batch_n = 0;
        for (unsigned k = 0; k < 8192; k++)
            if (changed_columns[k].world)
                memcpy(&batch[batch_n++], &changed_columns[k], sizeof *batch);
        memset(changed_columns, 0, sizeof changed_columns);
        changed_n = 0;
        next = c.updates ? 0 : SESSIONS;
    }
    // A large batch for many players takes several ticks.
    for (unsigned left = 60000; next < SESSIONS && left; next++) {
        Session *s = &sessions[next];
        if (!s->player || !s->voxy)
            continue;
        left -= batch_n < left ? batch_n : left;
        World *w = world_of(ctx, s->world);
        static int64_t positions[8192];
        unsigned n = 0;
        for (unsigned k = 0; w && k < batch_n; k++)
            if (batch[k].world == w->hash && in_view(s, s->world, batch[k].x, batch[k].z, c.radius))
                positions[n++] = (int64_t)batch[k].x << 32 | (uint32_t)batch[k].z;
        if (!n)
            continue;
        begin();
        varint(n);
        for (unsigned k = 0; k < n; k++)
            put(positions[k], 8);
        send_on(ctx, s->conn, LSS("dirty_columns"));
    }
}

static int send_column(uint64_t ctx, Session *s, World *w, Want *want, const uint8_t *body, unsigned len,
                       int64_t time, int source, int zstd) {
    begin();
    put(want->pos, 8);
    text(world_text(w));
    put(time, 8);
    put(source, 1);
    put(zstd, 1);
    varint(len);
    bytes(body, len);
    return send_on(ctx, s->conn, LSS("voxel_column"));
}

// Answers as much of one player's request as this tick allows. Runs in the player's region.
static void serve(uint64_t ctx, Session *s, int64_t tick, Config c) {
    CalciteV1Location loc;
    int64_t now;
    if (calcite_v1_player_location(ctx, s->player, (uint8_t *)&loc, sizeof loc) != sizeof loc ||
        calcite_v1_player_connection(ctx, s->player, &s->conn) || calcite_v1_server_now_millis(ctx, &now))
        return;
    s->world = loc.world;
    s->x = loc.x;
    s->z = loc.z;
    if (s->voxy_world != loc.world) {
        // Requests carry no dimension. Those made before the change belong to the old one.
        if (s->voxy_world)
            s->wants = 0;
        s->voxy_world = loc.world;
        memset(s->recent, 0, sizeof s->recent);
    }
    World *w = world_of(ctx, loc.world);
    if (!w || !s->wants)
        return;
    int disk = disk_enabled(c, world_text(w)) && s->caps & CAP_ZSTD;
    // With more players than chunk reads per tick, they take turns.
    unsigned players = voxy_players ? voxy_players : 1;
    unsigned share = c.columns / players;
    if (!share)
        share = (s->rank + (uint64_t)tick) % players < c.columns;
    unsigned looks = players < 16 ? 96 : 1536 / players, tickets = 16, more = share;
    struct {
        int64_t pos;
        uint8_t type;
    } answers[96];
    unsigned answered = 0;
    while (s->next < s->wants && s->done[s->next / 32] & 1u << s->next % 32)
        s->next++;
    for (unsigned i = s->next; i < s->wants && looks; i++) {
        if (s->done[i / 32] & 1u << i % 32)
            continue;
        looks--;
        Want *want = &s->want[i];
        int x = want->pos >> 32, z = (int32_t)want->pos;
        unsigned type = 0, slot = mix(x, z, 0) % 256;
        if (x < -1875000 || x >= 1875000 || z < -1875000 || z >= 1875000 || !in_view(s, loc.world, x, z, c.radius))
            type = NOT_GENERATED;
        else if (want->time > 0 && unchanged(w, x, z, want->time))
            type = UP_TO_DATE;
        else if (s->recent[slot].tick && s->recent[slot].pos == want->pos &&
                 tick - s->recent[slot].tick < SENT_AGAIN && want->time < s->recent[slot].time)
            goto done; // Sent moments ago and not yet acknowledged by a newer time. The client retries if it is lost.
        if (!type) {
            Cached *e = cached_column(loc.world, x, z);
            if (e && (e->mask != c.mask || (e->zstd && !(s->caps & CAP_ZSTD)) || (!w->watched && now - e->cached_at >= c.ttl * 1000)))
                e = NULL;
            if (!e) {
                if (disk && prepared(ctx, loc.world, x, z, tick))
                    continue;
                int32_t y;
                int rc = calcite_v1_terrain_top_y(ctx, loc.world, x * 16, z * 16,
                                                  CALCITE_V1_HEIGHTMAP_WORLD_SURFACE, &y);
                if (rc == CALCITE_V1_STATUS_PENDING && c.generation) {
                    if (tickets) {
                        tickets--;
                        rc = calcite_v1_terrain_request(ctx, loc.world, x * 16, z * 16);
                        if (rc == CALCITE_V1_STATUS_BUDGET_EXCEEDED)
                            tickets = 0;
                        else if (rc && rc != CALCITE_V1_STATUS_PENDING)
                            type = NOT_GENERATED;
                    }
                    if (!type)
                        continue;
                } else if (rc)
                    type = NOT_GENERATED;
                else {
                    wanted[VOXY] = tick;
                    if (!more || fuel_left(VOXY) < column_fuel(c) || !quota(s, VOXY, tick, c.bandwidth, c))
                        continue;
                    more--;
                    e = read_column(ctx, loc.world, x, z, c, now);
                    if (!e)
                        type = NOT_GENERATED;
                }
            }
            if (e) {
                int empty = !e->zstd && e->len == 2 && !column_arena[e->base];
                if ((want->time > 0 && want->time >= e->time && !known_change(w, x, z, want->time)) ||
                    (empty && want->time <= 0))
                    type = UP_TO_DATE;
                else {
                    if (!quota(s, VOXY, tick, c.bandwidth, c))
                        break;
                    spend(s, VOXY, e->len);
                    if (!send_column(ctx, s, w, want, column_arena + e->base, e->len, e->time,
                                     e->stored ? FROM_STORE : FROM_CHUNK, e->zstd)) {
                        s->recent[slot].pos = want->pos;
                        s->recent[slot].tick = tick;
                        s->recent[slot].time = e->time;
                    }
                }
            }
        }
        if (type) {
            answers[answered].pos = want->pos;
            answers[answered++].type = type;
        }
    done:
        s->done[i / 32] |= 1u << i % 32;
    }
    if (!answered)
        return;
    unsigned fresh = 0;
    for (unsigned i = 0; i < answered; i++)
        fresh += answers[i].type == UP_TO_DATE;
    if (fresh && s->summaries && w->watched) {
        // Verified now, so a later summary can vouch for these columns. This must arrive first.
        begin();
        put(1, 1);
        text(world_text(w));
        zigzag(now / 1000);
        varint(fresh);
        for (unsigned i = 0; i < answered; i++)
            if (answers[i].type == UP_TO_DATE) {
                put(answers[i].pos, 8);
                zigzag(0);
            }
        send_on(ctx, s->conn, LSS("col_stamps"));
    }
    begin();
    varint(answered);
    for (unsigned i = 0; i < answered; i++) {
        put(answers[i].type, 1);
        put(answers[i].pos, 8);
    }
    send_on(ctx, s->conn, LSS("batch_response"));
}
