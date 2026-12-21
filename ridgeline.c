#include "calcite_v1.h"

#define CURRENT ((uint64_t)CALCITE_V1_HANDLE_CONNECTION << 56)
#define JOB 0x52494447u
#define RADIUS 64
#define STRIDE 4
#define SAMPLES (64 / STRIDE)
#define TEXT(s) (const uint8_t *)(s), sizeof(s) - 1

static const char channel[] = "distant_horizons:msg";
static const char world[] = "minecraft:overworld";
enum { LEVEL = 2, INIT = 3, CONFIG = 4, REQUEST = 7, RESPONSE = 8, SPLIT = 10 };

typedef struct {
    uint64_t player, pos;
    uint32_t future;
    uint32_t reserved; // Keep the internal message padding initialized.
} Job;

static uint8_t packet[131072];
static unsigned end;

static void put(uint64_t value, unsigned bytes) {
    while (bytes) packet[end++] = value >> (8 * --bytes);
}

static void bytes(const uint8_t *p, unsigned n) {
    while (n--) packet[end++] = *p++;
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
    unsigned stop = end;
    end = offset;
    put(stop - offset - 4, 4);
    end = stop;
}

static void start(unsigned type) {
    end = 0;
    put(17, 2);
    put(type, 2);
}

static int send(uint64_t ctx, uint64_t connection) {
    return calcite_v1_custom_payload_send(ctx, connection, TEXT(channel), packet, end);
}

static void reply(uint64_t ctx, uint64_t connection, uint32_t future, int available) {
    start(RESPONSE);
    put(future, 4);
    put(available, 1);
    if (available) {
        put(future, 4);
        put(0, 4); // No beacon beams.
    }
    send(ctx, connection);
}

static uint64_t read_be(const uint8_t *p, unsigned n) {
    uint64_t value = 0;
    while (n--) value = value * 256 + *p++;
    return value;
}

static int overworld(const uint8_t *p, unsigned n) {
    if (n != sizeof(world) - 1) return 0;
    for (unsigned i = 0; i < n; i++) if (p[i] != world[i]) return 0;
    return 1;
}

static void receive(uint64_t ctx, const uint8_t *p, unsigned n) {
    if (n < 4 || read_be(p, 2) != 17) return;
    unsigned type = read_be(p + 2, 2);
    if (type == CONFIG && n == 43) {
        start(CONFIG);
        put(1, 1); // SURFACE_ONLY
        put(RADIUS, 4);
        put(0, 4); put(0, 4); put(0, 4); // No fixed generation center.
        put(2, 4); // Requests per second.
        put(0, 1); put(0, 4); // No live updates.
        put(0, 1); put(0, 4); put(1, 4); // No sync on login.
        put(0, 4); // No client bandwidth override.
        send(ctx, CURRENT);
    } else if (type == INIT && n >= 6 && read_be(p + 4, 2) == n - 6 &&
               overworld(p + 6, n - 6)) {
        start(LEVEL);
        string(TEXT(world));
        string(TEXT("")); // Use the client's server address for cache isolation.
        string(TEXT(world));
        int64_t now;
        if (calcite_v1_server_now_millis(ctx, &now)) return;
        put(now, 8);
        send(ctx, CURRENT);
    } else if (type == REQUEST && n >= 19) {
        Job job = { .future = read_be(p + 4, 4) };
        unsigned len = read_be(p + 8, 2);
        if (len > n - 19) return;
        unsigned sync = p[18 + len];
        if (sync > 1 || n != 19 + len + sync * 8) return;
        job.pos = read_be(p + 10 + len, 8);
        if (sync || !overworld(p + 10, len) || (job.pos & 255) != 6 ||
            calcite_v1_connection_player(ctx, CURRENT, &job.player) ||
            calcite_v1_message_send(ctx, CALCITE_V1_MESSAGE_TARGET_PLAYER, job.player,
                                    JOB, (uint8_t *)&job, sizeof job, 0))
            reply(ctx, CURRENT, job.future, 0);
    }
}

typedef struct { uint16_t height, id; } Column;
static Column surface[SAMPLES][SAMPLES];
static uint32_t states[SAMPLES * SAMPLES];
static unsigned count;

static Column column(unsigned x, unsigned z) {
    return surface[x / STRIDE][z / STRIDE];
}

static int sample(uint64_t ctx, uint64_t level, int x, int z) {
    count = 0;
    for (int i = 0; i < SAMPLES; i++) {
        for (int j = 0; j < SAMPLES; j++) {
            CalciteV1BlockPos pos = {x + i * STRIDE + STRIDE / 2, 0, z + j * STRIDE + STRIDE / 2};
            if (calcite_v1_terrain_top_y(ctx, level, pos.x, pos.z,
                                         CALCITE_V1_HEIGHTMAP_WORLD_SURFACE, &pos.y) ||
                pos.y <= -64 || pos.y > 320) return 0;
            uint32_t state;
            pos.y--;
            if (calcite_v1_terrain_block_get(ctx, level, (uint8_t *)&pos, sizeof pos, &state))
                return 0;
            unsigned id = 0;
            while (id < count && states[id] != state) id++;
            if (id == count) states[count++] = state;
            surface[i][j] = (Column){pos.y + 65, id};
        }
    }
    return 1;
}

// Each column has one sky-lit span down to the world floor. DH stores the
// point fields in separate passes, with bottom Y relative to the previous span.
static void blob(int x0, int x1, int z0, int z1) {
    unsigned offset = end;
    put(0, 4);
    for (int field = 0; field < 5; field++)
        for (int x = x0; x < x1; x++)
            for (int z = z0; z < z1; z++) {
                Column c = column(x, z);
                switch (field) {
                case 0: put(1, 1); break;
                case 1: varint((c.id << 2) | 3); break;
                case 2: varint(c.height); break;
                case 3: varint(c.height * 2); break;
                case 4: put(15, 1); break;
                }
            }
    length_at(offset);
}

static uint32_t checksum(uint64_t pos) {
    uint32_t points = 1, steps = 1, modes = 1;
    for (int x = 0; x < 64; x++)
        for (int z = 0; z < 64; z++) {
            Column c = column(x, z);
            uint32_t hash = c.id ^ c.height ^ 0x0f000000u;
            points = points * 31 + 31 + hash;
            steps = steps * 31 + 5;
            modes *= 31;
        }
    uint32_t hash = pos ^ (pos >> 32);
    return ((hash * 31 + points) * 17 + steps) * 43 + modes;
}

static int encode(uint64_t ctx, Job job, int64_t now) {
    start(SPLIT);
    put(job.future, 4);
    put(0, 4);
    put(job.pos, 8);
    put(checksum(job.pos), 4);
    blob(1, 63, 1, 63);
    blob(0, 64, 0, 1);
    blob(0, 64, 63, 64);
    blob(63, 64, 0, 64);
    blob(0, 1, 0, 64);
    put(4096, 4);
    for (int i = 0; i < 4096; i++) put(5, 1);
    put(4096, 4);
    for (int i = 0; i < 4096; i++) put(0, 1);
    unsigned offset = end;
    put(0, 4);
    put(count, 4);
    // 256 names of at most 255 bytes plus the biome fit alongside the five blobs.
    static const char prefix[] = "minecraft:plains_DH-BSW_";
    for (unsigned i = 0; i < count; i++) {
        uint8_t name[255];
        int n = calcite_v1_block_state_name(ctx, states[i], name, sizeof name);
        if (n <= 0 || n > (int)sizeof name) return 0;
        int len = 0;
        while (len < n && name[len] != '[') len++;
        put(sizeof(prefix) - 1 + len, 2);
        bytes(TEXT(prefix));
        bytes(name, len);
    }
    length_at(offset);
    put(3, 1); put(0, 1); // Format 3, uncompressed.
    put(1, 1); put(0, 1); put(0, 1);
    put(now, 8);
    put(now, 8);
    length_at(8);
    put(1, 1);
    return 1;
}

static int coordinate(uint64_t bits) {
    return (int)((bits & 0x0fffffff) ^ 0x08000000) - 0x08000000;
}

static void serve(uint64_t ctx, Job job) {
    uint64_t connection, level;
    if (calcite_v1_player_connection(ctx, job.player, &connection)) return;
    CalciteV1Location loc;
    int64_t tick, now;
    static int64_t served = -1;
    double x = coordinate(job.pos >> 8) * 64.0;
    double z = coordinate(job.pos >> 36) * 64.0;
    int available = 0;
    if (calcite_v1_player_location(ctx, job.player, (uint8_t *)&loc, sizeof loc) == sizeof loc &&
        !calcite_v1_world_by_name(ctx, TEXT(world), &level) && loc.world == level &&
        x >= -30000000 && x <= 30000000 - 64 && z >= -30000000 && z <= 30000000 - 64 &&
        __builtin_fabs(loc.x - x - 32) <= RADIUS * 16 &&
        __builtin_fabs(loc.z - z - 32) <= RADIUS * 16 &&
        !calcite_v1_server_tick(ctx, &tick) && served != tick) {
        served = tick;
        if (!calcite_v1_server_now_millis(ctx, &now) && sample(ctx, level, x, z) && encode(ctx, job, now))
            available = !send(ctx, connection);
    }
    reply(ctx, connection, job.future, available);
}

uint32_t calcite_v1_plugin_abi(void) { return CALCITE_V1_ABI_VERSION; }
int32_t calcite_v1_on_load(uint64_t ctx) {
    return calcite_v1_channel_register(ctx, TEXT(channel), 1u << CALCITE_V1_PROTOCOL_STATE_PLAY);
}
int32_t calcite_v1_on_unload(uint64_t ctx) { (void)ctx; return 0; }

int32_t calcite_v1_on_call(uint64_t ctx, uint32_t kind, uint64_t target, uint32_t n) {
    if (kind != CALCITE_V1_CALL_KIND_MESSAGE) return 0;
    uint8_t input[192];
    if (target == JOB && n == sizeof(Job)) {
        Job job;
        if (calcite_v1_invocation_input(ctx, (uint8_t *)&job, n) == (int)n) serve(ctx, job);
    } else if (n <= sizeof input && calcite_v1_invocation_input(ctx, input, n) == (int)n) {
        receive(ctx, input, n);
    }
    return 0;
}
