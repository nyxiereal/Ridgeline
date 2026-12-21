// The planner suggests sections. Only Calcite may generate chunks or write the world.
#define FLIGHT 0x464c5954u
#define PLAN_SIZE 16
static uint64_t plan_op, plan_time, moved_at, plan[PLAN_SIZE];
static unsigned plan_at, plan_len, plan_chunk;
static int64_t next_plan;
static int idle;

static void read_plan(uint64_t ctx, unsigned n) {
    uint64_t op;
    if (n != 8 || calcite_v1_invocation_input(ctx, (uint8_t *)&op, 8) != 8 || !op || op != plan_op)
        return;
    plan_op = 0;
    uint8_t buf[19 + 8 + sizeof plan];
    Text data = file_result(ctx, op, buf, sizeof buf);
    if (data.n < 8 || data.n % 8)
        return;
    uint64_t stamp = read_be(data.p, 8);
    int64_t now;
    if (stamp <= plan_time || calcite_v1_server_now_millis(ctx, &now) ||
        stamp > (uint64_t)now || (uint64_t)now - stamp > 1500)
        return;
    plan_time = stamp;
    plan_at = plan_chunk = 0;
    plan_len = data.n / 8 - 1;
    idle = !plan_len && stamp >= moved_at;
    for (unsigned i = 0; i < plan_len; i++)
        plan[i] = read_be(data.p + 8 + 8 * i, 8);
}

static void follow(uint64_t ctx, int64_t tick) {
    static CalciteV1PlayerInfo players[256];
    static uint64_t last[32];
    static unsigned last_n, last_radius;
    Config c = config(ctx);
    uint64_t world;
    if (!c.flight || !c.baked || c.mask || !c.generation ||
        calcite_v1_world_by_name(ctx, TEXT("minecraft:overworld"), &world))
        return;
    if (tick < next_plan && plan_at == plan_len)
        return;
    int bytes = calcite_v1_server_players(ctx, (uint8_t *)players, sizeof players);
    if (bytes <= 0 || bytes > (int)sizeof players || bytes % sizeof *players)
        return;
    unsigned count = bytes / sizeof *players;
    if (tick >= next_plan) {
        // A one-shot task can be consumed before its player binds or its callback runs.
        for (unsigned i = 0; i < JOBS; i++) {
            Pending *q = &queue[i];
            if (q->job.player && tick - q->last_run > 8) {
                calcite_v1_task_cancel(ctx, q->task);
                // A tick cutoff can leave the encoder halfway through a field.
                if (active == i)
                    active = JOBS;
                q->offset = 0;
                q->last_run = tick;
                if (schedule(ctx, i, 1))
                    finish(i);
            }
        }
        uint64_t positions[32];
        unsigned n = 0;
        int moved = 0;
        for (unsigned i = 0; i < count && n < 32; i++) {
            CalciteV1PlayerInfo *p = &players[i];
            if (p->world != world)
                continue;
            uint64_t x = (uint32_t)(int32_t)__builtin_floor(p->x);
            uint64_t z = (uint32_t)(int32_t)__builtin_floor(p->z);
            positions[n] = (x << 32) | z;
            if (positions[n] != last[n])
                moved = 1;
            n++;
        }
        next_plan = tick + 4;
        if (!n)
            return;
        static int64_t heartbeat;
        moved |= last_n != n || last_radius != c.radius;
        if (idle && !moved && tick < heartbeat)
            return;
        int64_t now;
        if (calcite_v1_server_now_millis(ctx, &now))
            return;
        if (moved)
            moved_at = now;
        idle = 0;
        heartbeat = tick + 1200;
        last_n = n;
        last_radius = c.radius;
        memcpy(last, positions, n * sizeof *last);
        start(0);
        end = 0;
        put(now, 8);
        put(c.radius, 4);
        put(n, 4);
        for (unsigned i = 0; i < n; i++)
            put(positions[i], 8);
        for (unsigned i = 0; i < JOBS; i++) {
            Pending *q = &queue[i];
            if (q->job.player && q->world == world && q->job.type == REQUEST && !q->job.sync &&
                q->checked && !q->version && !needs_live(q->job.pos)) {
                put(coordinate(q->job.pos >> 8), 4);
                put(coordinate(q->job.pos >> 36), 4);
            }
        }
        uint64_t op;
        calcite_v1_async_file(ctx, CALCITE_V1_FILE_OP_WRITE, TEXT("flight"), packet, end, UINT32_MAX, &op);
        if (!calcite_v1_async_file(ctx, CALCITE_V1_FILE_OP_READ, TEXT("route"), NULL, 0, FLIGHT, &op))
            plan_op = op;
    }

    // Recheck the live directory, including after a turn, teleport or dimension change.
    unsigned budget = 64;
    while (budget && plan_at < plan_len) {
        uint64_t pos = plan[plan_at];
        int64_t x = (int64_t)coordinate(pos >> 8) * 64, z = (int64_t)coordinate(pos >> 36) * 64;
        int allowed = 0;
        if ((pos & 255) == 6 && x >= -30000000 && x <= 30000000 - 64 &&
            z >= -30000000 && z <= 30000000 - 64)
            for (unsigned i = 0; i < count; i++) {
                CalciteV1PlayerInfo *p = &players[i];
                if (p->world == world && __builtin_fabs(p->x - x - 32) <= c.radius * 16 &&
                    __builtin_fabs(p->z - z - 32) <= c.radius * 16) {
                    allowed = 1;
                    break;
                }
            }
        while (allowed && plan_chunk < 16) {
            if (!budget)
                return;
            int rc = calcite_v1_terrain_request(ctx, world, x + (plan_chunk / 4) * 16,
                                                z + (plan_chunk % 4) * 16);
            if (rc == CALCITE_V1_STATUS_BUDGET_EXCEEDED)
                return;
            if (rc && rc != CALCITE_V1_STATUS_PENDING)
                break;
            budget--;
            plan_chunk++;
        }
        plan_chunk = 0;
        plan_at++;
    }
}
