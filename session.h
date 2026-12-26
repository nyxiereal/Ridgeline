// Settings, and what each player's client has agreed to.
typedef struct {
    unsigned radius, rate, ttl, generation, updates, slices, mask, baked, flight;
    unsigned dh, voxy, columns, update_seconds, compress, bandwidth, total_bandwidth;
    unsigned bounds, far, far_distance, markers, maps;
    int center_x, center_z;
    Text prefix, server_key;
} Config;

static const char defaults[] =
    "radius = 64\nrequests_per_second = 2\ncache_seconds = 120\ngeneration = 1\nupdates = 1\n"
    "slices_per_tick = 24\nanti_xray = 0\nbaked_overworld = 0\nflight_prefetch = 0\n"
    "distant_horizons = 1\nvoxy = 1\ncolumns_per_tick = 4\nupdate_seconds = 10\ncompression = 1\n"
    "bandwidth = 0\ntotal_bandwidth = 0\ngeneration_radius = 0\ngeneration_center_x = 0\n"
    "generation_center_z = 0\nlevel_prefix = \"\"\nserver_key = \"\"\nfar_players = 0\n"
    "far_player_distance = 2048\nfar_player_markers = 0\nmap_data = 1\n";

// Returns the trimmed value of `key = value`, or an empty text.
static Text setting(Text file, Text key) {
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
        return (Text){file.p + j, stop - j};
    }
    return (Text){0};
}

static int option(Text file, Text key, int fallback, int min, int max) {
    Text t = setting(file, key);
    unsigned i = t.n && *t.p == '-', first = i;
    int64_t value = 0;
    while (i < t.n && t.p[i] >= '0' && t.p[i] <= '9' && value <= 1ll << 40)
        value = value * 10 + t.p[i++] - '0';
    if (first)
        value = -value;
    return i > first && value >= min && value <= max ? value : fallback;
}

// DH accepts letters, digits, dashes and underscores in keys.
static Text key_option(Text file, Text key) {
    Text t = setting(file, key);
    if (t.n < 2 || *t.p != '"')
        return (Text){0};
    unsigned n = 1;
    for (; n < t.n && t.p[n] != '"'; n++) {
        unsigned c = t.p[n] | 32;
        if ((c < 'a' || c > 'z') && (t.p[n] < '0' || t.p[n] > '9') && t.p[n] != '-' && t.p[n] != '_')
            return (Text){0};
    }
    return n < t.n && n <= 64 ? (Text){t.p + 1, n - 1} : (Text){0};
}

static Config config(uint64_t ctx) {
    static uint8_t data[8192], text[8192];
    static unsigned text_n;
    static Config c;
    static int parsed;
    int n = calcite_v1_config_read(ctx, data, sizeof data);
    Text file = {data, n > 0 && n <= (int)sizeof data ? n : 0};
    if (parsed && equal(file, (Text){text, text_n}))
        return c;
    parsed = 0;
    memcpy(text, data, file.n);
    text_n = file.n;
    file.p = text;
#define OPT(key, d, lo, hi) option(file, (Text){TEXT(key)}, d, lo, hi)
    c = (Config){.radius = OPT("radius", 64, 4, 512),
                 .rate = OPT("requests_per_second", 2, 1, 64),
                 .ttl = OPT("cache_seconds", 120, 1, 3600),
                 .generation = OPT("generation", 1, 0, 1),
                 .updates = OPT("updates", 1, 0, 1),
                 .slices = OPT("slices_per_tick", 24, 1, 96),
                 .mask = OPT("anti_xray", 0, 0, 1),
                 .baked = OPT("baked_overworld", 0, 0, 1),
                 .flight = OPT("flight_prefetch", 0, 0, 1),
                 .dh = OPT("distant_horizons", 1, 0, 1),
                 .voxy = OPT("voxy", 1, 0, 1),
                 .columns = OPT("columns_per_tick", 4, 1, 16),
                 .update_seconds = OPT("update_seconds", 10, 1, 300),
                 // Calcite adds missing keys on load, so only a hand-edited file uses this fallback.
                 .compress = OPT("compression", 0, 0, 1),
                 .bandwidth = OPT("bandwidth", 0, 0, 1000000),
                 .total_bandwidth = OPT("total_bandwidth", 0, 0, 1000000),
                 .bounds = OPT("generation_radius", 0, 0, 1875000),
                 .center_x = OPT("generation_center_x", 0, -1875000, 1875000),
                 .center_z = OPT("generation_center_z", 0, -1875000, 1875000),
                 .far = OPT("far_players", 0, 0, 1),
                 .far_distance = OPT("far_player_distance", 2048, 128, 16384),
                 .markers = OPT("far_player_markers", 0, 0, 1),
                 .maps = OPT("map_data", 1, 0, 1),
                 .prefix = key_option(file, (Text){TEXT("level_prefix")}),
                 .server_key = key_option(file, (Text){TEXT("server_key")})};
    parsed = 1;
    return c;
}

// The DH session config, in wire order.
typedef struct {
    uint8_t plan, updates, sync;
    int gen_distance, center_x, center_z, bounds, gen_rate, update_distance, sync_distance, sync_rate, bandwidth;
} DhConfig;

typedef struct {
    int64_t pos, time;
} Want;

typedef struct {
    uint8_t id[64];
    uint8_t n;
    unsigned count;
} Gear;

#define SESSIONS 256
#define WANTS 1024
enum { DH_NONE, DH_READY, DH_CLOSED };
typedef struct {
    uint64_t player, world, conn;
    int64_t seen;
    double x, z;

    uint8_t dh;
    DhConfig client;

    uint8_t voxy, caps, summaries, asked;
    int32_t ask_x, ask_z;
    unsigned ask_r, wants, next, rank;
    uint32_t ask_world;
    uint64_t voxy_world, task;
    int64_t served;
    uint32_t done[WANTS / 32];
    Want want[WANTS];
    struct {
        int64_t pos, tick, time;
    } recent[256];

    // Bytes this player may still receive, for DH and for Voxy.
    int64_t credit[2], credit_tick[2];

    uint8_t prefs, view, share, pose, mounted, gear_known;
    unsigned view_max, view_min, share_max, gear_version, epoch;
    int64_t roster_at;
    Gear gear[6];
} Session;
static Session sessions[SESSIONS];

static Session *session(uint64_t player, int create, int64_t tick) {
    Session *free = NULL;
    for (unsigned i = 0; player && i < SESSIONS; i++) {
        if (sessions[i].player == player)
            return &sessions[i];
        if (!sessions[i].player && !free)
            free = &sessions[i];
    }
    if (!player || !create || !free)
        return NULL;
    memset(free, 0, sizeof *free);
    free->player = player;
    free->seen = tick;
    return free;
}

// Clients introduce themselves once per connection, so what they said is kept with the player in a
// record that outlives a fault or a reload. It goes when they log out.
#define AGREED_VERSION 1
typedef struct {
    uint8_t version, dh, voxy, caps, summaries, prefs, view, share;
    unsigned view_max, view_min, share_max;
    DhConfig client;
} Agreed;

static int keep(uint64_t ctx, unsigned owner, uint64_t key, Text name, const void *p, unsigned n) {
    uint8_t nbt[300] = {10, 7, 0, 4, 'd', 'a', 't', 'a', 0, 0, n >> 8, n};
    __builtin_memcpy(nbt + 12, p, n);
    return calcite_v1_data_write(ctx, owner, key, CALCITE_V1_LIFETIME_SESSION, name.p, name.n, nbt, n + 13);
}

static int kept(uint64_t ctx, unsigned owner, uint64_t key, Text name, void *p, unsigned n) {
    uint8_t nbt[300];
    if (calcite_v1_data_read(ctx, owner, key, CALCITE_V1_LIFETIME_SESSION, name.p, name.n, nbt, sizeof nbt) !=
        (int)n + 13)
        return 0;
    __builtin_memcpy(p, nbt + 12, n);
    return 1;
}

static void keep_session(uint64_t ctx, Session *s) {
    Agreed a = {AGREED_VERSION, s->dh, s->voxy, s->caps, s->summaries, s->prefs, s->view, s->share,
                s->view_max, s->view_min, s->share_max, s->client};
    keep(ctx, CALCITE_V1_DATA_OWNER_PLAYER, s->player, (Text){TEXT("agreed")}, &a, sizeof a);
}

static void resume_session(uint64_t ctx, uint64_t player, int64_t tick) {
    Agreed a;
    Session *s;
    if (!kept(ctx, CALCITE_V1_DATA_OWNER_PLAYER, player, (Text){TEXT("agreed")}, &a, sizeof a) ||
        a.version != AGREED_VERSION || !(s = session(player, 1, tick)))
        return;
    s->dh = a.dh;
    s->voxy = a.voxy;
    s->caps = a.caps;
    s->summaries = a.summaries;
    s->prefs = a.prefs;
    s->view = a.view;
    s->share = a.share;
    s->view_max = a.view_max;
    s->view_min = a.view_min;
    s->share_max = a.share_max;
    s->client = a.client;
    calcite_v1_player_connection(ctx, player, &s->conn);
}

static int lower(int a, int b) { return a < b ? a : b; }
static int is_nether(Text name) { return IS(name, "minecraft:the_nether"); }

static unsigned sync_rate(Config c) { return c.baked && c.rate > 4 ? 4 : c.rate; }

// What this server would accept from any client.
static DhConfig dh_limits(Config c, Text world) {
    int scale = is_nether(world) ? 8 : 1;
    return (DhConfig){.plan = 2, // CHUNKS_ONLY
                      .updates = c.updates,
                      .sync = 1,
                      .gen_distance = c.radius,
                      .center_x = c.center_x / scale,
                      .center_z = c.center_z / scale,
                      .bounds = c.bounds,
                      .gen_rate = c.rate,
                      .update_distance = c.radius,
                      .sync_distance = c.baked && !c.mask && c.radius > 24 ? 24 : c.radius,
                      .sync_rate = sync_rate(c),
                      .bandwidth = c.bandwidth};
}

// DH narrows each value to what both sides accept. The server alone sets the generation bounds.
static DhConfig dh_agreed(Config c, Session *s, Text world) {
    DhConfig ours = dh_limits(c, world);
    if (!s || s->dh != DH_READY)
        return ours;
    DhConfig *their = &s->client;
    // Plans: 0 surface then chunks, 1 surface only, 2 chunks only, 3 disabled. Only 3 turns ours off.
    if (their->plan == 3)
        ours.plan = 3;
    ours.updates &= their->updates;
    ours.sync &= their->sync;
    ours.gen_distance = lower(ours.gen_distance, their->gen_distance);
    ours.gen_rate = lower(ours.gen_rate, their->gen_rate);
    ours.update_distance = lower(ours.update_distance, their->update_distance);
    ours.sync_distance = lower(ours.sync_distance, their->sync_distance);
    ours.sync_rate = lower(ours.sync_rate, their->sync_rate);
    if (their->bandwidth > 0 && (!ours.bandwidth || their->bandwidth < ours.bandwidth))
        ours.bandwidth = their->bandwidth;
    return ours;
}

// Calcite stops a callback after 20 million instructions, and disables the plugin when that keeps
// happening. All callbacks also share 10 ms per tick. Each expensive step estimates its cost, and the
// two protocols share this many estimated instructions per tick.
#define FUEL 15000000u
enum { DH, VOXY };
static unsigned fuel[2], fuel_limit = FUEL;
static int64_t fuel_tick = -1, wanted[2] = {-100, -100};

static void fuel_at(int64_t tick) {
    if (tick != fuel_tick)
        fuel[DH] = fuel[VOXY] = 0;
    fuel_tick = tick;
}

static unsigned fuel_left(unsigned kind) {
    unsigned left = fuel[DH] + fuel[VOXY] < fuel_limit ? fuel_limit - fuel[DH] - fuel[VOXY] : 0;
    int both = fuel_tick - wanted[!kind] <= 2;
    // Half of a reduced limit is too little for one step, so the protocols take turns.
    if (both && fuel_limit < FUEL)
        return (fuel_tick & 1) == kind ? left : 0;
    // While both have work, each keeps to its half after its first step.
    if (!both || !fuel[kind])
        return left;
    unsigned own = fuel[kind] < FUEL / 2 ? FUEL / 2 - fuel[kind] : 0;
    return own < left ? own : left;
}

static void burn(unsigned kind, unsigned cost) { fuel[kind] += cost < FUEL ? cost : FUEL; }

// Limits are in kilobytes per second, as in DH. Zero means no limit.
static int64_t refill(int64_t *credit, int64_t *at, int64_t tick, unsigned limit) {
    if (!limit)
        return *credit = 1 << 30;
    int64_t each = limit * 50 + 1, passed = tick - *at;
    if (passed > 0 || *credit > each) {
        *credit += each * (passed < 20 ? passed : 20);
        if (*credit > each)
            *credit = each;
        *at = tick;
    }
    return *credit;
}

static int64_t total_credit, total_tick = -1, burst_tick = -1;
static int64_t burst;

// Limits bursts as well, when a batch of disk reads finishes together.
static unsigned quota(Session *s, unsigned kind, int64_t tick, unsigned limit, Config c) {
    if (tick != burst_tick) {
        burst_tick = tick;
        burst = 2u << 20;
    }
    int64_t left = refill(&total_credit, &total_tick, tick, c.total_bandwidth);
    if (left > burst)
        left = burst;
    int64_t own = s ? refill(&s->credit[kind], &s->credit_tick[kind], tick, limit) : left;
    if (left > own)
        left = own;
    return left > 0 ? left : 0;
}

static void spend(Session *s, unsigned kind, unsigned n) {
    burst -= n;
    total_credit -= n;
    if (s)
        s->credit[kind] -= n;
}
