// LSS far players: where other players are beyond the entity tracking range. Off by default,
// because it tells every LSS client the positions of players who can't see them.
#define FAR_TICKS 10
enum { SNEAK = 1, GLIDE = 2, SWIM = 4 };

typedef struct {
    uint8_t listed, known, moving, yaw, pitch, pose, mounted;
    int32_t x, y, z;
    unsigned gear_version;
    int64_t tick;
} Seen;
static Seen seen[SESSIONS][SESSIONS];

typedef struct {
    Text type;
    uint8_t uuid[16];
    int32_t at[3];
    uint8_t yaw, pitch;
} Mount;

static int32_t sixteenths(double v) { return __builtin_floor(v * 16 + 0.5); }
static uint8_t angle(float v) { return (int)__builtin_floorf(v * 256 / 360); }
static double tag_number(Text t) {
    uint64_t bits = read_be(t.p, t.n);
    if (t.n == 8) {
        double d;
        memcpy(&d, &bits, 8);
        return d;
    }
    float f;
    uint32_t half = bits;
    memcpy(&f, &half, 4);
    return t.n == 4 ? f : 0;
}

// The API doesn't say what a player rides, but their saved data does.
static int mount_of(uint64_t ctx, uint64_t entity, Mount *m) {
    int n = calcite_v1_entity_nbt_read(ctx, entity, column_snapshot, sizeof column_snapshot);
    int ok = 0;
    tags = column_tags;
    if (n > 0 && n < (int)sizeof column_snapshot && (root(column_snapshot, n, 0) || root(column_snapshot, n, 1))) {
        unsigned ride = FIELD(1, "RootVehicle"), entity_tag = ride ? FIELD(ride, "Entity") : 0;
        if (entity_tag) {
            Text uuid = tags[FIELD(entity_tag, "UUID")].value;
            unsigned pos = FIELD(entity_tag, "Pos"), turn = FIELD(entity_tag, "Rotation");
            m->type = tags[FIELD(entity_tag, "id")].value;
            ok = m->type.n && m->type.n <= 256 && uuid.n == 16 && tags[pos].count == 3 && tags[turn].count == 2;
            if (ok) {
                memcpy(m->uuid, uuid.p, 16);
                for (unsigned i = 0; i < 3; i++)
                    m->at[i] = sixteenths(tag_number(tags[pos + 1 + i].value));
                m->yaw = angle(tag_number(tags[turn + 1].value));
                m->pitch = angle(tag_number(tags[turn + 2].value));
            }
        }
    }
    tags = chunk_tags;
    return ok;
}

static void gear_changed(Session *s, unsigned after) {
    static const Text slots_[] = {{TEXT("head")}, {TEXT("chest")}, {TEXT("legs")},
                                  {TEXT("feet")}, {TEXT("mainhand")}, {TEXT("offhand")}};
    for (unsigned i = 0; i < 6; i++) {
        Gear *g = &s->gear[i];
        unsigned item = after ? find(after, slots_[i]) : 0;
        Text id = item ? tags[FIELD(item, "id")].value : (Text){0};
        g->n = id.n <= sizeof g->id ? id.n : 0;
        memcpy(g->id, id.p, g->n);
        unsigned count = item ? FIELD(item, "count") : 0;
        g->count = count ? read_be(tags[count].value.p, tags[count].value.n) : 1;
    }
    s->gear_known = 1;
    s->gear_version++;
}

static void action(Session *s, Text what) {
    static const struct {
        Text name;
        uint8_t on, off;
    } poses[] = {{{TEXT("glide_start")}, GLIDE, 0}, {{TEXT("glide_stop")}, 0, GLIDE},
                 {{TEXT("swim_start")}, SWIM, 0}, {{TEXT("swim_stop")}, 0, SWIM}};
    for (unsigned i = 0; i < 4; i++)
        if (equal(what, poses[i].name))
            s->pose = (s->pose | poses[i].on) & ~poses[i].off;
    if (IS(what, "mount"))
        s->mounted = 1;
    if (IS(what, "dismount"))
        s->mounted = 0;
}

static unsigned entry_word(Text *names, unsigned *n, Text name) {
    for (unsigned i = 0; i < *n; i++)
        if (equal(names[i], name))
            return i;
    names[*n] = name;
    return (*n)++;
}

static void far_players(uint64_t ctx, Session *s, int64_t tick, Config c) {
    static CalciteV1PlayerInfo online[SESSIONS];
    static Session *who[SESSIONS];
    static CalciteV1EntitySnapshot body[SESSIONS];
    unsigned me = s - sessions;
    if (!c.far || !(s->caps & CAP_FAR) || !s->prefs || !s->view || (tick + me) % FAR_TICKS)
        return;
    int size = calcite_v1_server_players(ctx, (uint8_t *)online, sizeof online);
    if (size <= 0 || size > (int)sizeof online)
        return;
    unsigned count = size / sizeof *online, shown = 0;
    CalciteV1PlayerInfo *self = NULL;
    for (unsigned i = 0; i < count; i++)
        if (online[i].player == s->player)
            self = &online[i];
    World *w = self ? world_of(ctx, self->world) : NULL;
    if (!w)
        return;
    double max = c.far_distance, min = s->view_min;
    if (s->view_max && s->view_max < max)
        max = s->view_max;
    uint8_t visible[SESSIONS] = {0};
    for (unsigned i = 0; i < count; i++) {
        CalciteV1PlayerInfo *p = &online[i];
        Session *t = session(p->player, 1, tick);
        who[i] = NULL;
        if (p == self || p->world != self->world || p->game_mode == 3 || !t)
            continue;
        double dx = p->x - self->x, dz = p->z - self->z, far = dx * dx + dz * dz;
        uint64_t entity;
        // A client that reported preferences decides whether, and how far, it is shown.
        if (far > max * max || far < min * min || (t->prefs && !t->share) ||
            (t->prefs && t->share_max && far > (double)t->share_max * t->share_max) ||
            calcite_v1_player_entity(ctx, p->player, &entity) ||
            calcite_v1_entity_snapshot(ctx, entity, (uint8_t *)&body[i], sizeof *body) != sizeof *body ||
            body[i].flags & 16 || body[i].health <= 0)
            continue;
        who[i] = t;
        visible[t - sessions] = 1;
        shown++;
    }
    Seen *row = seen[me];
    int full = !s->roster_at;
    unsigned added = 0, removed = 0;
    if (full) {
        s->epoch++;
        memset(row, 0, sizeof seen[me]);
        s->roster_at = tick;
    }
    for (unsigned i = 0; i < SESSIONS; i++) {
        added += visible[i] && !row[i].listed;
        removed += !visible[i] && row[i].listed;
    }
    if (full || added || removed) {
        begin();
        varint(s->epoch);
        put(full, 1);
        varint(added);
        for (unsigned i = 0; i < count; i++)
            if (who[i] && !row[who[i] - sessions].listed) {
                varint(who[i] - sessions);
                put(online[i].uuid_most, 8);
                put(online[i].uuid_least, 8);
                text((Text){online[i].name, online[i].name_len <= 16 ? online[i].name_len : 16});
            }
        varint(removed);
        for (unsigned i = 0; i < SESSIONS; i++) {
            if (!visible[i] && row[i].listed)
                varint(i);
            if (!visible[i])
                memset(&row[i], 0, sizeof row[i]);
            row[i].listed = visible[i];
        }
        send_on(ctx, s->conn, LSS("far_player_roster"));
    }
    // At most 73 entries fit the 512-word dictionary of one message.
    for (unsigned i = 0; shown && i < count;) {
        static Text names[512];
        static Mount mounts[73];
        static struct {
            uint16_t player, mount;
            int16_t v[3];
            uint8_t gear;
        } entries[73];
        unsigned words = 0, n = 0, rides = 0;
        for (; i < count && n < 73; i++) {
            Session *t = who[i];
            if (!t)
                continue;
            CalciteV1EntitySnapshot *b = &body[i];
            Seen *r = &row[t - sessions];
            Seen next = {.listed = 1, .known = 1, .yaw = angle(b->yaw), .pitch = angle(b->pitch),
                         .pose = t->pose | (b->flags & 2 ? SNEAK : 0), .mounted = t->mounted,
                         .x = sixteenths(b->x), .y = sixteenths(b->y), .z = sixteenths(b->z),
                         .gear_version = t->gear_version, .tick = tick};
            int moved = next.x != r->x || next.y != r->y || next.z != r->z;
            next.moving = r->known && moved;
            int gear = t->gear_known && (!r->known || r->gear_version != next.gear_version);
            // Repeat the last position once when a player stops, so the client sees zero speed.
            if (r->known && !moved && !r->moving && !gear && !t->mounted && r->mounted == next.mounted &&
                r->yaw == next.yaw && r->pitch == next.pitch && r->pose == next.pose) {
                r->tick = tick;
                continue;
            }
            int32_t step[3] = {next.x - r->x, next.y - r->y, next.z - r->z};
            for (unsigned k = 0; k < 3; k++) {
                // Sixteenths of a block per interval, to 1/256 of a block per second.
                int64_t v = next.moving && tick > r->tick ? (int64_t)step[k] * 320 / (tick - r->tick) : 0;
                entries[n].v[k] = v > 16384 ? 16384 : v < -16384 ? -16384 : v;
            }
            entries[n].player = i;
            entries[n].gear = gear;
            entries[n].mount = 0;
            for (unsigned k = 0; gear && k < 6; k++)
                if (t->gear[k].n)
                    entry_word(names, &words, (Text){t->gear[k].id, t->gear[k].n});
            uint64_t entity;
            if (t->mounted && rides < 4 && !calcite_v1_player_entity(ctx, online[i].player, &entity) &&
                mount_of(ctx, entity, &mounts[rides])) {
                // The type name lives in the snapshot buffer, which the next player overwrites.
                static uint8_t types[4][256];
                memcpy(types[rides], mounts[rides].type.p, mounts[rides].type.n);
                mounts[rides].type.p = types[rides];
                entry_word(names, &words, mounts[rides].type);
                entries[n].mount = ++rides;
            }
            *r = next;
            n++;
        }
        if (!n)
            break;
        begin();
        varint(s->epoch);
        text(world_text(w));
        varint(FAR_TICKS);
        varint(words);
        for (unsigned k = 0; k < words; k++)
            text(names[k]);
        varint(n);
        for (unsigned k = 0; k < n; k++) {
            Session *t = who[entries[k].player];
            Seen *r = &row[t - sessions];
            varint(t - sessions);
            put(entries[k].gear | (entries[k].mount ? 2 : 0), 1);
            put(r->x, 4);
            put(r->y, 4);
            put(r->z, 4);
            put(r->yaw, 1);
            put(r->yaw, 1);
            put(r->pitch, 1);
            put(r->pose, 1);
            for (unsigned v = 0; v < 3; v++)
                put((uint16_t)entries[k].v[v], 2);
            for (unsigned g = 0; entries[k].gear && g < 6; g++) {
                Gear *item = &t->gear[g];
                varint(item->n ? entry_word(names, &words, (Text){item->id, item->n}) + 1 : 0);
                if (item->n)
                    varint(item->count);
            }
            if (entries[k].mount) {
                Mount *m = &mounts[entries[k].mount - 1];
                varint(entry_word(names, &words, m->type));
                bytes(m->uuid, 16);
                for (unsigned v = 0; v < 3; v++)
                    put(m->at[v], 4);
                put(m->yaw, 1);
                put(m->pitch, 1);
            }
        }
        send_on(ctx, s->conn, LSS("far_player_updates"));
    }
}
