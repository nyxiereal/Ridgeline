// Both protocols against one simulated server: every message, limits, bad input and several players.
import assert from 'node:assert/strict'
import { existsSync, mkdirSync, readFileSync, rmSync, writeFileSync } from 'node:fs'
import { zstdCompressSync, zstdDecompressSync } from 'node:zlib'
import { be, byte, compound, tag, utf } from './nbt.mjs'
import { be64, chunk, Sim } from './sim.mjs'

const DH = 'distant_horizons:msg'
const uvar = v => { const out = []; for (v = BigInt.asUintN(64, BigInt(v)); v >= 128n; v >>= 7n) out.push(Number(v & 127n) | 128); return Buffer.from([...out, Number(v)]) }
const zig = v => uvar(BigInt(v) << 1n ^ BigInt(v) >> 63n)
const str = s => Buffer.concat([uvar(Buffer.byteLength(s)), Buffer.from(s)])
const cat = (...parts) => Buffer.concat(parts)

// Rejects what the clients reject: short data, and bytes left over.
class In {
  constructor(b) { this.b = b; this.at = 0 }
  take(n) { assert(n >= 0 && this.at + n <= this.b.length, 'truncated'); return this.b.subarray(this.at, this.at += n) }
  u8() { return this.take(1)[0] }
  bool() { const v = this.u8(); assert(v <= 1); return v === 1 }
  i16() { return this.take(2).readInt16BE() }
  i32() { return this.take(4).readInt32BE() }
  u16() { return this.take(2).readUInt16BE() }
  long() { return this.take(8).readBigInt64BE() }
  uvar() { let v = 0n, s = 0n, b; do { b = this.u8(); v |= BigInt(b & 127) << s; s += 7n; assert(s <= 70n) } while (b > 127); return v }
  var() { return Number(BigInt.asIntN(32, this.uvar())) }
  zig() { const v = this.uvar(); return Number(BigInt.asIntN(64, v >> 1n ^ -(v & 1n))) }
  str() { return this.take(this.var()).toString() }
  utf() { return this.take(this.u16()).toString() }
  end(v) { assert.equal(this.at, this.b.length, 'trailing bytes'); return v }
}
const at = (x, z) => BigInt(x) << 32n | BigInt.asUintN(32, BigInt(z))
const place = pos => [Number(pos >> 32n), Number(BigInt.asIntN(32, pos))]

function container(d, words, entries, least) {
  const bits = d.u8()
  if (!bits) { const w = words[d.var()]; assert(w !== undefined); return () => w }
  assert(bits >= least && bits <= 15)
  const names = Array.from({ length: d.var() }, () => { const w = words[d.var()]; assert(w !== undefined); return w })
  const per = Math.floor(64 / bits), n = Math.ceil(entries / per), at = d.at
  d.take(n * 8)
  return i => {
    const k = Number(d.b.readBigUInt64BE(at + Math.floor(i / per) * 8) >> BigInt(i % per * bits) & (1n << BigInt(bits)) - 1n)
    assert(k < names.length)
    return names[k]
  }
}

// The body of an LSS protocol 20 column, checked as strictly as its own parser does.
function column(body) {
  const d = new In(body), words = Array.from({ length: d.var() }, () => d.str()), sections = new Map()
  const n = d.var()
  assert.equal(n === 0, words.length === 0)
  for (let i = 0; i < n; i++) {
    const y = d.take(1).readInt8(), solid = d.i16(), fluid = d.i16()
    const block = container(d, words, 4096, 4), biome = container(d, words, 64, 1)
    const light = () => { const v = d.bool() ? d.take(2048) : null; return i => v ? v[i >> 1] >> (i & 1) * 4 & 15 : 0 }
    const lamp = light(), sky = light()
    assert(!sections.has(y))
    sections.set(y, { solid, fluid, block, biome, lamp, sky })
  }
  return d.end({ words, sections })
}

const lss = {
  session_config: d => ({ version: d.var(), on: d.bool(), radius: d.var(), generation: d.bool(), data: d.var(), policy: d.at < d.b.length ? d.var() : null }),
  voxel_column: d => ({ pos: place(d.long()), world: d.str(), time: Number(d.long()), source: d.u8(), zstd: d.u8(), body: d.take(d.var()) }),
  batch_response: d => Array.from({ length: d.var() }, () => ({ type: d.u8(), pos: place(d.long()) })),
  dirty_columns: d => Array.from({ length: d.var() }, () => place(d.long())),
  region_summary: d => {
    assert.equal(d.u8(), 1)
    const out = { world: d.str(), x: d.zig(), z: d.zig(), r: d.var(), seconds: [] }
    for (let i = 0, v = 0; i < (2 * out.r + 1) ** 2; i++) out.seconds.push(v += d.zig())
    return out
  },
  col_stamps: d => {
    assert.equal(d.u8(), 1)
    const out = { world: d.str(), base: d.zig() }
    out.stamps = Array.from({ length: d.var() }, () => [place(d.long()), out.base + d.zig()])
    return out
  },
  far_player_roster: d => ({ epoch: d.var(), full: d.bool(),
    added: Array.from({ length: d.var() }, () => ({ id: d.var(), uuid: [d.long(), d.long()], name: d.str() })),
    removed: Array.from({ length: d.var() }, () => d.var()) }),
  far_player_updates: d => {
    const out = { epoch: d.var(), world: d.str(), every: d.var() }, words = Array.from({ length: d.var() }, () => d.str())
    out.players = Array.from({ length: d.var() }, () => {
      const p = { id: d.var(), flags: d.u8(), x: d.i32() / 16, y: d.i32() / 16, z: d.i32() / 16, yaw: d.u8(), head: d.u8(), pitch: d.u8(),
        pose: d.u8(), v: [d.i16() / 256, d.i16() / 256, d.i16() / 256] }
      if (p.flags & 1) p.gear = Array.from({ length: 6 }, () => { const w = d.var(); return w ? [words[w - 1], d.var()] : null })
      if (p.flags & 2) p.mount = { type: words[d.var()], uuid: [d.long(), d.long()], x: d.i32() / 16, y: d.i32() / 16, z: d.i32() / 16, yaw: d.u8(), pitch: d.u8() }
      return p
    })
    return out
  }
}
const dh = {
  1: d => ({ reason: d.utf() }),
  2: d => ({ key: d.utf(), server: d.utf(), level: d.utf(), now: Number(d.long()) }),
  4: d => ({ plan: d.u8(), distance: d.i32(), x: d.i32(), z: d.i32(), bounds: d.i32(), rate: d.i32(), updates: d.bool(), updateDistance: d.i32(),
    sync: d.bool(), syncDistance: d.i32(), syncRate: d.i32(), bandwidth: d.i32() }),
  6: d => ({ future: d.i32(), code: d.i32(), text: d.utf() }),
  8: d => ({ future: d.i32(), data: d.bool() ? { id: d.i32(), beacons: Array.from({ length: d.i32() }, () => d.take(16)) } : null }),
  9: d => ({ level: d.utf(), data: { id: d.i32(), beacons: Array.from({ length: d.i32() }, () => d.take(16)) } }),
  10: d => ({ id: d.i32(), bytes: d.take(d.i32()), first: d.bool() })
}
const names = { 1: 'close', 2: 'level', 4: 'config', 6: 'error', 8: 'response', 9: 'update', 10: 'split' }

// Everything one player received, decoded.
const read = (sim, p) => sim.take(p).map(([name, b, tick]) => {
  const d = new In(b)
  if (name !== DH) return { kind: name.slice(4), tick, ...{ v: d.end(lss[name.slice(4)](d)) } }
  assert.equal(d.u16(), 17)
  const type = d.u16()
  return { kind: names[type], tick, v: d.end(dh[type](d)) }
})
const only = (list, kind) => list.filter(m => m.kind === kind).map(m => m.v)
const one = (list, kind) => { const found = only(list, kind); assert.equal(found.length, 1, `${found.length} ${kind} in ${list.map(m => m.kind)}`); return found[0] }

const say = (sim, p, name, ...parts) => sim.say(p, 'lss:' + name, cat(...parts))
const hello = (sim, p, caps = 11, version = 20) => say(sim, p, 'handshake_c2s', uvar(version), uvar(caps))
const want = (sim, p, list) => say(sim, p, 'batch_chunk_req', uvar(list.length), ...list.map(([x, z, time = -1]) => cat(be64(at(x, z)), be64(time))))
const summary = (sim, p, world, x, z, r) => say(sim, p, 'region_summary_req', byte(1), str(world), zig(x), zig(z), uvar(r))

const open = { plan: 2, distance: 4096, x: 0, z: 0, bounds: 0, rate: 100, updates: 1, updateDistance: 4096, sync: 1, syncDistance: 4096, syncRate: 100, bandwidth: 0 }
const head = type => cat(be(17, 2), be(type, 2))
function config(sim, p, change = {}) {
  const c = { ...open, ...change }
  sim.say(p, DH, cat(head(4), byte(c.plan), be(c.distance), be(c.x), be(c.z), be(c.bounds), be(c.rate), byte(c.updates), be(c.updateDistance),
    byte(c.sync), be(c.syncDistance), be(c.syncRate), be(c.bandwidth)))
}
const section = (x, z, detail = 6) => be64(BigInt(detail) | (BigInt(x) & 0xfffffffn) << 8n | (BigInt(z) & 0xfffffffn) << 36n)
const ask = (sim, p, future, x, z, { time, detail = 6, level = 'minecraft:overworld' } = {}) =>
  sim.say(p, DH, cat(head(7), be(future), utf(level), section(x, z, detail), byte(time === undefined ? 0 : 1), ...(time === undefined ? [] : [be64(time)])))

// Terrain with caves of light, water, block properties and a hidden ore.
const ground = (x, z) => 60 + (x + z & 3)
const terrain = {
  block: (x, y, z) => y === -64 ? 'minecraft:bedrock' : y === -20 && x === 3 ? 'minecraft:diamond_ore'
    : y === 10 && x > 8 ? 'minecraft:cave_air' : y < ground(x, z) ? 'minecraft:stone'
      : y <= 61 ? 'minecraft:water[level=0]' : y === 70 && x === 7 && z === 7 ? 'minecraft:oak_log[axis=x]'
        : y === 66 && x === 1 ? 'minecraft:oak_leaves[distance=1,persistent=true,waterlogged=true]' : 'minecraft:air',
  biome: (x, y, z) => y < 0 ? 'minecraft:deep_dark' : x < 8 ? 'minecraft:river' : 'minecraft:plains',
  sky: (x, y, z) => y >= ground(x, z) ? 15 : 0,
  lamp: (x, y) => y === 10 && x > 8 ? 7 : 0
}
const land = chunk(terrain), empty = chunk()
const wet = name => /water|lava/.test(name) && !/waterlogged=false/.test(name)

function matches(body, { surface = false } = {}) {
  const { words, sections } = column(body)
  for (const [sy, s] of sections) {
    let solid = 0, fluid = 0
    for (let i = 0; i < 4096; i++) {
      const x = i & 15, z = i >> 4 & 15, y = sy * 16 + (i >> 8), got = s.block(i)
      const top = [70, 66, 61, 62, 63, 60].find(h => !/air/.test(terrain.block(x, h, z)))
      let expected = terrain.block(x, y, z)
      if (surface) {
        let above = 90
        while (/air/.test(terrain.block(x, above, z))) above--
        if (y < above) expected = terrain.block(x, above, z)
        assert.equal(s.lamp(i), y < above ? 0 : terrain.lamp(x, y, z))
        assert.equal(s.sky(i), y < above ? 0 : terrain.sky(x, y, z))
      } else {
        assert.equal(s.sky(i), terrain.sky(x, y, z), `sky at ${[x, y, z]}`)
        assert.equal(s.lamp(i), terrain.lamp(x, y, z))
        if (x % 4 === 2 && z % 4 === 2 && (y & 3) === 2) assert.equal(s.biome((y & 15) >> 2 << 4 | z >> 2 << 2 | x >> 2), terrain.biome(x, y, z))
      }
      assert.equal(got, expected, `block at ${[x, y, z]}`)
      if (!/air/.test(got)) solid++
      if (wet(got)) fluid++
    }
    assert.deepEqual([s.solid, s.fluid], [solid, fluid])
  }
  return { words, sections }
}

const tests = {
  'LSS handshake picks a session config or stays silent'() {
    const sim = new Sim('radius = 100\n'), p = sim.join('A')
    hello(sim, p)
    assert.deepEqual(one(read(sim, p), 'session_config'), { version: 20, on: true, radius: 100, generation: true, data: 5141, policy: 0 })
    hello(sim, p, 3)
    assert.equal(one(read(sim, p), 'session_config').policy, null)
    hello(sim, p, 11, 19)
    assert.equal(sim.take(p).length, 0)
    // Voxy off still answers, so the client knows that it isn't a broken server.
    const off = new Sim('voxy = 0\n'), q = off.join('B')
    assert(![...off.channels].some(c => c.startsWith('lss:')))
    off.settings = 'voxy = 1\n'
    off.start()
    off.settings = 'voxy = 0\nmap_data = 0\n'
    hello(off, q)
    assert.deepEqual(one(read(off, q), 'session_config'), { version: 20, on: false, radius: 64, generation: true, data: 5141, policy: 3 })
    want(off, q, [[0, 0]])
    off.run(20)
    assert.equal(off.take(q).length, 0)
  },

  'A column holds the blocks, biomes and light of its chunk'() {
    const sim = new Sim(), p = sim.join('A')
    sim.chunks = () => land
    hello(sim, p)
    sim.run(2)
    want(sim, p, [[0, 0], [-3, 5]])
    sim.run(3)
    const got = only(read(sim, p), 'voxel_column')
    assert.deepEqual(got.map(c => c.pos), [[0, 0], [-3, 5]])
    for (const c of got) {
      assert.equal(c.world, 'minecraft:overworld')
      assert.equal(c.time, Math.floor(sim.now / 1000))
      assert.deepEqual([c.source, c.zstd], [0, 0])
      const { sections } = matches(c.body)
      // Sections -4 to 4 hold blocks. The sky above is sent for one section only.
      assert.deepEqual([...sections.keys()].sort((a, b) => a - b), [-4, -3, -2, -1, 0, 1, 2, 3, 4, 5])
    }
    writeFileSync('build/lss_column.bin', got[0].body)
  },

  'Columns are zstd frames only while every client reads them'() {
    const sim = new Sim('compression = 1\n'), p = sim.join('A')
    sim.chunks = () => land
    hello(sim, p)
    sim.run(2)
    want(sim, p, [[0, 0]])
    sim.run(2)
    const packed = one(read(sim, p), 'voxel_column')
    assert.deepEqual([packed.source, packed.zstd], [0, 1])
    const body = zstdDecompressSync(packed.body)
    assert(packed.body.length * 3 < body.length)
    matches(body)
    // A client without the zstd capability joins and asks for the same chunk.
    const q = sim.join('B')
    hello(sim, q, 1)
    sim.run(2)
    want(sim, q, [[0, 0], [1, 0]])
    sim.run(3)
    for (const c of only(read(sim, q), 'voxel_column')) {
      assert.equal(c.zstd, 0)
      assert.deepEqual(c.body, body)
    }
    want(sim, p, [[1, 0]])
    sim.run(2)
    assert.equal(one(read(sim, p), 'voxel_column').zstd, 0)
    // Many sizes and shapes of data go through the encoder.
    for (let seed = 1; seed < 40; seed++) {
      let s = seed
      const random = n => (s = Math.imul(s, 1103515245) + 12345 >>> 0, (s >>> 8) % n), kinds = 1 + random(200)
      const grid = Array.from({ length: 24 * 4096 }, () => 'my:block_' + (random(9) ? 0 : random(kinds)))
      sim.chunks = () => chunk({ block: (x, y, z) => grid[(y + 64) * 256 + z * 16 + x] })
      sim.players.delete(q.id)
      sim.run()
      sim.take(p)
      sim.run(110)
      want(sim, p, [[seed, 40]])
      sim.run(2)
      const c = one(read(sim, p), 'voxel_column')
      const { sections } = column(c.zstd ? zstdDecompressSync(c.body) : c.body)
      for (const [y, s] of sections) for (let i = 0; i < 4096; i += 17) assert.equal(s.block(i), grid[(y + 4) * 4096 + i])
    }
  },

  'Hidden blocks, light and cave biomes stay secret with anti_xray'() {
    const sim = new Sim('anti_xray = 1\n'), p = sim.join('A')
    sim.chunks = () => land
    hello(sim, p)
    sim.run(2)
    want(sim, p, [[0, 0]])
    sim.run(3)
    const { words, sections } = matches(one(read(sim, p), 'voxel_column').body, { surface: true })
    assert(!words.some(w => /diamond|deep_dark|bedrock|cave_air/.test(w)), words.join())
    assert(sections.has(-4))
  },

  'Requests end as columns, current or not generated'() {
    const sim = new Sim('generation = 1\nradius = 16\n'), p = sim.join('A')
    sim.chunks = (w, x) => x === 1 ? empty : land
    hello(sim, p, 3)
    sim.run(2)
    const now = Math.floor(sim.now / 1000)
    want(sim, p, [[0, 0], [1, 0], [0, 1, now + 5], [500, 0], [1, 1, 5]])
    sim.run(4)
    const got = read(sim, p)
    // Chunk 1,1 was full before, so the client gets an empty column that clears it.
    assert.deepEqual(only(got, 'voxel_column').map(c => c.pos), [[0, 0], [1, 1]])
    assert.deepEqual([...only(got, 'voxel_column')[1].body], [0, 0])
    assert.deepEqual(only(got, 'batch_response').flat().sort((a, b) => a.pos[0] - b.pos[0] || a.pos[1] - b.pos[1]),
      [{ type: 1, pos: [0, 1] }, { type: 1, pos: [1, 0] }, { type: 2, pos: [500, 0] }])
  },

  'Missing chunks generate once a ticket fits'() {
    const sim = new Sim(), p = sim.join('A')
    sim.chunks = () => land
    for (let x = 0; x < 20; x++) sim.pending.add(`1:${x}:0`)
    sim.most = 10
    hello(sim, p)
    sim.run(2)
    sim.take(p)
    want(sim, p, Array.from({ length: 20 }, (_, x) => [x, 0]))
    sim.run(1)
    assert.deepEqual(sim.tickets.map(t => t[1]), [0, 1, 2, 3, 4, 5, 6, 7, 8, 9])
    assert.equal(sim.take(p).length, 0)
    sim.most = Infinity
    sim.pending.clear()
    sim.run(10)
    assert.equal(only(read(sim, p), 'voxel_column').length, 20)
    // Without generation the client learns that the chunk doesn't exist.
    sim.settings = 'generation = 0\n'
    sim.pending.add('1:30:0')
    sim.tickets.length = 0
    want(sim, p, [[30, 0]])
    sim.run(2)
    assert.deepEqual(one(read(sim, p), 'batch_response'), [{ type: 2, pos: [30, 0] }])
    assert.equal(sim.tickets.length, 0)
  },

  'A new request replaces the old one and an empty one cancels'() {
    const sim = new Sim('columns_per_tick = 1\n'), p = sim.join('A')
    sim.chunks = () => land
    hello(sim, p)
    sim.run(2)
    want(sim, p, Array.from({ length: 50 }, (_, x) => [x, 0]))
    sim.run(3)
    want(sim, p, [[0, 9], [1, 9]])
    sim.run(5)
    const got = only(read(sim, p), 'voxel_column').map(c => c.pos)
    assert.equal(got.length, 5)
    assert.deepEqual(got.slice(-2), [[0, 9], [1, 9]])
    want(sim, p, Array.from({ length: 50 }, (_, x) => [x, 3]))
    sim.run(1)
    want(sim, p, [])
    sim.take(p)
    sim.run(20)
    assert.equal(sim.take(p).length, 0)
  },

  'columns_per_tick bounds the chunk reads of all players'() {
    const sim = new Sim('columns_per_tick = 3\n')
    sim.chunks = () => land
    const players = Array.from({ length: 5 }, (_, i) => sim.join('P' + i, { z: i * 160 + 8 }))
    for (const p of players) hello(sim, p)
    sim.run(2)
    players.forEach((p, i) => want(sim, p, Array.from({ length: 12 }, (_, x) => [x, i * 10])))
    for (let i = 0; i < 20; i++) {
      const before = sim.reads
      sim.run()
      assert.equal(sim.reads - before, 3)
    }
    for (const p of players) assert.equal(only(read(sim, p), 'voxel_column').length, 12)
  },

  'Bandwidth settings limit Voxy columns'() {
    const sim = new Sim('columns_per_tick = 16\nbandwidth = 100\n'), p = sim.join('A')
    sim.chunks = () => land
    hello(sim, p)
    sim.run(2)
    want(sim, p, Array.from({ length: 900 }, (_, i) => [i % 30, Math.floor(i / 30)]))
    sim.run(100)
    const bytes = only(read(sim, p), 'voxel_column').reduce((n, c) => n + c.body.length, 0)
    assert(bytes > 300_000 && bytes < 650_000, bytes)
  },

  'Malformed, truncated and oversized LSS input is ignored'() {
    const sim = new Sim(), p = sim.join('A')
    sim.chunks = () => land
    const good = { handshake_c2s: cat(uvar(20), uvar(11)), batch_chunk_req: cat(uvar(1), be64(at(0, 0)), be64(-1)),
      region_summary_req: cat(byte(1), str('minecraft:overworld'), zig(0), zig(0), uvar(2)), far_player_prefs: cat(byte(1), uvar(0), uvar(0), byte(1), uvar(0)) }
    for (const [name, b] of Object.entries(good)) {
      for (let i = 0; i < b.length; i++) say(sim, p, name, b.subarray(0, i))
      say(sim, p, name, b, byte(0))
      say(sim, p, name, Buffer.alloc(16387, 255))
    }
    sim.run(5)
    assert.equal(sim.take(p).length, 0)
    hello(sim, p)
    sim.take(p)
    say(sim, p, 'batch_chunk_req', uvar(1025), Buffer.alloc(1025 * 16))
    say(sim, p, 'region_summary_req', byte(1), str('minecraft:overworld'), zig(0), zig(0), uvar(66))
    say(sim, p, 'region_summary_req', byte(2), str('minecraft:overworld'), zig(0), zig(0), uvar(1))
    say(sim, p, 'region_summary_req', byte(1), str('minecraft:nowhere'), zig(0), zig(0), uvar(1))
    say(sim, p, 'unknown', byte(1))
    sim.run(5)
    assert.equal(sim.take(p).length, 0)
    // Positions at the ends of the number range are refused, not read.
    want(sim, p, [[2147483647, -2147483648], [-1875001, 0]])
    sim.run(3)
    assert.deepEqual(one(read(sim, p), 'batch_response').map(a => a.type), [2, 2])
    assert.equal(sim.reads, 0)
    // The largest valid request still works.
    want(sim, p, Array.from({ length: 1024 }, (_, i) => [i % 32, i >> 5, Math.floor(sim.now / 1000) + 9]))
    sim.run(20)
    assert.equal(only(read(sim, p), 'batch_response').flat().length, 1024)
  },

  'A flood of messages from one client is dropped'() {
    const sim = new Sim(), p = sim.join('A'), q = sim.join('B')
    for (let i = 0; i < 1000; i++) hello(sim, p)
    hello(sim, q)
    assert.equal(sim.take(p).length, 128)
    assert.equal(sim.take(q).length, 1)
    sim.run()
    hello(sim, p)
    assert.equal(sim.take(p).length, 1)
  },

  'Changed columns are announced, and sent again on request'() {
    const sim = new Sim('update_seconds = 2\n'), p = sim.join('A'), far = sim.join('B', { x: 90000 }), nether = sim.join('C', { world: 2n })
    sim.chunks = () => land
    for (const q of [p, far, nether]) hello(sim, q)
    sim.run(2)
    want(sim, p, [[2, 2]])
    sim.run(3)
    const time = one(read(sim, p).filter(m => m.kind === 'voxel_column'), 'voxel_column').time
    for (const q of [far, nether]) sim.take(q)
    sim.edit(1n, 40, 64, 40)
    sim.edit(1n, 41, 64, 41)
    sim.edit(1n, -1, 64, -1)
    sim.run(20)
    assert.equal(sim.take(p).length, 0)
    sim.run(30)
    assert.deepEqual(one(read(sim, p), 'dirty_columns').sort(), [[-1, -1], [2, 2]])
    assert.equal(sim.take(far).length + sim.take(nether).length, 0)
    const reads = sim.reads
    want(sim, p, [[2, 2, time]])
    sim.run(3)
    assert(one(read(sim, p), 'voxel_column').time > time)
    assert.equal(sim.reads, reads + 1)
    // A player's own edit goes out within a second, from the event alone.
    sim.event(15, tag(4, 'player', be64(p.id)), tag(11, 'pos', be(3), be(-1), be(64), be(65)))
    sim.run(22)
    assert.deepEqual(one(read(sim, p), 'dirty_columns'), [[-1, 4]])
  },

  'updates = 0 announces nothing'() {
    const sim = new Sim('update_seconds = 1\nupdates = 0\n'), p = sim.join('A')
    sim.chunks = () => land
    hello(sim, p)
    config(sim, p)
    sim.run(2)
    sim.take(p)
    sim.edit(1n, 0, 64, 0)
    sim.run(60)
    assert.equal(sim.take(p).length, 0)
  },

  'A summary and stamps let a returning client skip known columns'() {
    const sim = new Sim('update_seconds = 1\n'), p = sim.join('A')
    sim.chunks = () => land
    hello(sim, p)
    sim.run(2)
    const start = Math.floor(sim.now / 1000)
    sim.now += 60_000
    sim.edit(1n, 600, 64, -5)
    sim.run(2)
    const second = Math.floor(sim.now / 1000)
    sim.take(p)
    summary(sim, p, 'minecraft:overworld', 0, 0, 2)
    sim.run(2)
    const got = one(read(sim, p), 'region_summary')
    assert.deepEqual([got.world, got.x, got.z, got.r], ['minecraft:overworld', 0, 0, 2])
    // Block 600,-5 is in chunk region 1,-1, which is entry (1 + 2) + (-1 + 2) * 5.
    got.seconds.forEach((v, i) => i === 8 ? assert(Math.abs(v - second) <= 1) : assert(Math.abs(v - start) <= 1, `${i}: ${v}`))
    want(sim, p, [[3, 3, second + 1], [37, -1, start + 1]])
    sim.run(3)
    const answers = read(sim, p)
    const order = answers.map(m => m.kind)
    assert(order.indexOf('col_stamps') < order.indexOf('batch_response') && order.includes('col_stamps'))
    const stamps = one(answers, 'col_stamps')
    assert.deepEqual(stamps.stamps, [[[3, 3], stamps.base]])
    assert(Math.abs(stamps.base - sim.now / 1000) <= 1)
    assert.deepEqual(one(answers, 'voxel_column').pos, [37, -1])
    // Without the change log the plugin can vouch for nothing.
    const blind = new Sim('', { audit: false }), q = blind.join('B')
    hello(blind, q)
    blind.run(2)
    blind.take(q)
    summary(blind, q, 'minecraft:overworld', 0, 0, 1)
    blind.run(2)
    assert.deepEqual(one(read(blind, q), 'region_summary').seconds, Array(9).fill(-1))
  },

  'Clients that never asked for a summary get no stamps'() {
    const sim = new Sim(), p = sim.join('A')
    hello(sim, p)
    sim.run(2)
    sim.take(p)
    want(sim, p, [[0, 0, Math.floor(sim.now / 1000) + 5]])
    sim.run(2)
    assert.deepEqual(read(sim, p).map(m => m.kind), ['batch_response'])
  },

  'Missed changes make every older copy suspect'() {
    const sim = new Sim(), p = sim.join('A')
    sim.chunks = () => land
    hello(sim, p)
    config(sim, p)
    sim.run(2)
    want(sim, p, [[0, 0]])
    sim.run(2)
    const time = one(read(sim, p), 'voxel_column').time
    sim.now += 10_000
    sim.changes.set(1n, { rows: [], missed: 1e18 })
    sim.run(2)
    const reads = sim.reads
    want(sim, p, [[0, 0, time]])
    sim.run(50)
    assert.equal(only(read(sim, p), 'voxel_column').length, 1)
    assert.equal(sim.reads, reads + 1)
  },

  'The change record survives a clean stop and not a crash'() {
    const sim = new Sim(), p = sim.join('A')
    sim.run(2)
    sim.now += 100_000
    sim.edit(1n, 5, 64, 5)
    sim.run(2)
    const known = Math.floor(sim.now / 1000) + 5
    sim.now += 100_000
    const again = (saved, now) => {
      const next = new Sim('', { saved, now }), q = next.join('A')
      next.chunks = () => land
      hello(next, q)
      config(next, q)
      next.run(2)
      next.take(q)
      want(next, q, [[0, 0, known], [9, 9, known - 50], [0, 0, known - 50]])
      next.run(5)
      const got = read(next, q)
      ask(next, q, 1, 1, 1, { time: known * 1000 })
      next.run(5)
      return [only(got, 'batch_response').flat().map(a => a.pos), next.take(q, DH).map(m => m[1].length)]
    }
    const crashed = new Map(sim.saved)
    sim.event(CALCITE_STOPPING)
    // Chunk 9,9 never changed. Chunk 0,0 changed after the older copy.
    assert.deepEqual(again(new Map(sim.saved), sim.now + 5000)[0], [[0, 0], [9, 9]])
    assert.deepEqual(again(new Map(sim.saved), sim.now + 5000)[1], [9])
    assert.deepEqual(again(crashed, sim.now + 5000)[0], [])
    // Loading a record marks it as used, so a crash in the next run is noticed too.
    const saved = new Map(sim.saved)
    again(saved, sim.now + 5000)
    assert.deepEqual(again(saved, sim.now + 9000)[0], [])
    // Damaged records are dropped.
    for (const cut of [0, 1, 24, 30]) {
      const bad = new Map([['changes', sim.saved.get('changes').subarray(0, cut)]])
      assert.deepEqual(again(bad, sim.now + 5000)[0], [])
    }
  },

  'A dimension change drops old requests and serves the new world'() {
    const sim = new Sim('columns_per_tick = 1\n'), p = sim.join('A')
    sim.chunks = () => land
    hello(sim, p)
    config(sim, p)
    sim.run(2)
    want(sim, p, Array.from({ length: 40 }, (_, x) => [x, 0]))
    ask(sim, p, 5, 0, 0)
    sim.run(3)
    p.world = 4n
    sim.take(p)
    sim.run(10)
    const between = read(sim, p)
    assert.equal(only(between, 'voxel_column').length, 0)
    // A section of a world that the player left is refused.
    assert.deepEqual(one(between, 'error'), { future: 5, code: 1, text: 'Outside Ridgeline range' })
    want(sim, p, [[0, 0]])
    // DH writes dots as D and slashes as S.
    ask(sim, p, 6, 0, 0, { level: 'my:miningSworldD1' })
    sim.run(60)
    const got = read(sim, p)
    assert.equal(one(got, 'voxel_column').world, 'my:mining/world.1')
    assert.equal(one(got, 'response').future, 6)
  },

  'Clients keep what they agreed to after a fault or a reload'() {
    for (const restart of ['fault', 'reload']) {
      const sim = new Sim('requests_per_second = 20\nupdate_seconds = 1\ncompression = 1\n'), a = sim.join('A'), b = sim.join('B')
      sim.chunks = () => land
      config(sim, a)
      hello(sim, b)
      sim.run(2)
      sim.take(a)
      for (let i = 0; i < 6; i++) ask(sim, a, 50 + i, i, 0)
      // Early enough that every section still waits, and the first is being sampled.
      sim.run(restart === 'fault' ? 5 : 1)
      const before = only(read(sim, a), 'response').map(r => r.future)
      sim[restart]()
      sim.run(12)
      const warned = (sim.log ?? []).filter(l => l.startsWith('Calcite stopped a call')).length
      assert.equal(warned, restart === 'fault' ? 1 : 0)
      const after = read(sim, a), lost = only(after, 'error')
      assert(lost.every(e => e.code === 0))
      assert.deepEqual([...before, ...lost.map(e => e.future)].sort(), [50, 51, 52, 53, 54, 55], 'every request has one answer')
      // The client doesn't say hello again.
      want(sim, b, [[0, 0]])
      ask(sim, a, 70, 0, 0)
      sim.run(150)
      assert.equal(one(read(sim, b), 'voxel_column').zstd, 1)
      assert.equal(only(read(sim, a), 'response').filter(r => r.future === 70).length, 1)
      sim.edit(1n, 5, 64, 5)
      sim.run(150)
      assert.equal(one(read(sim, b), 'dirty_columns').length, 1)
      assert.equal(only(read(sim, a), 'update').length, 1)
    }
  },

  'Both protocols keep going with the smaller limit after several faults'() {
    const sim = new Sim('requests_per_second = 20\nslices_per_tick = 96\ncolumns_per_tick = 16\n'), a = sim.join('A'), b = sim.join('B')
    sim.chunks = () => land
    config(sim, a)
    hello(sim, b)
    sim.run(2)
    for (let i = 0; i < 4; i++) { sim.fault(); sim.run(45) }
    read(sim, a)
    for (let i = 0; i < 5; i++) ask(sim, a, i, i, 3)
    want(sim, b, Array.from({ length: 200 }, (_, i) => [-(i % 20) - 1, -Math.floor(i / 20) - 1]))
    sim.run(400)
    assert.equal(only(read(sim, a), 'response').length, 5)
    assert.equal(only(read(sim, b), 'voxel_column').length, 200)
  },

  'Without the persistence capability Voxy clients still get columns after a fault'() {
    const sim = new Sim('', { saved: null }), p = sim.join('A')
    sim.chunks = () => land
    hello(sim, p)
    sim.run(2)
    sim.fault()
    sim.take(p)
    want(sim, p, [[0, 0]])
    sim.run(12)
    matches(one(read(sim, p), 'voxel_column').body)
  },

  'Prepared Voxy files are served as they are, and only while current'() {
    const settings = 'baked_overworld = 1\nupdate_seconds = 1\n'
    const packed = zstdCompressSync(Buffer.from([0, 0]))
    const file = (time, change = b => b) => change(cat(section(0, 0), be64(time), ...Array(16).fill(cat(be(packed.length), packed))))
    const path = 'baked/voxy/0000000000000006'
    const serve = (files, caps = 3, run = () => {}) => {
      const sim = new Sim(settings, { files }), p = sim.join('A')
      sim.chunks = () => land
      hello(sim, p, caps)
      sim.run(2)
      run(sim)
      want(sim, p, [[1, 2, 5]])
      sim.run(4)
      return one(read(sim, p), 'voxel_column')
    }
    const time = 1_799_999_000_000
    const good = serve(new Map([[path, file(time)]]))
    assert.deepEqual([good.source, good.zstd, good.time, good.body.toString('hex')], [3, 1, time / 1000, packed.toString('hex')])
    // A client that can't unpack zstd gets live terrain. So does one whose file is damaged or old.
    assert.equal(serve(new Map([[path, file(time)]]), 1).zstd, 0)
    for (const bad of [new Map(), new Map([[path, file(time, b => b.subarray(0, -1))]]), new Map([[path, file(time, b => cat(b, byte(0)))]]),
      new Map([[path, cat(section(1, 0), file(time).subarray(8))]]), new Map([[path, file(1_900_000_000_000)]]), new Map([[path, file(0)]]),
      new Map([[path, Buffer.alloc(100, 255)]])])
      assert.deepEqual([serve(bad).source, serve(bad).zstd], [0, 0])
    const files = new Map([[path, file(time)], ['baked/0000000000000006', byte(0)]])
    const edited = serve(files, 3, sim => { sim.edit(1n, 17, 64, 33); sim.run(2) })
    assert.equal(edited.zstd, 0)
    assert.equal(files.size, 0)
    if (process.argv.includes('--bake')) {
      assert(existsSync('build/columns.bin'))
      const baked = readFileSync('build/columns.bin')
      const got = serve(new Map([[path, cat(section(0, 0), baked.subarray(8))]]).set(path, cat(section(0, 0), be64(time), baked.subarray(16))))
      const { sections, words } = column(zstdDecompressSync(got.body))
      assert(words.includes('minecraft:oak_log[axis=x]'))
      assert.equal(sections.get(-4).block(0), 'minecraft:stone')
    }
  },

  'Far players follow the setting, preferences, distance and pose'() {
    const sim = new Sim('far_players = 1\nfar_player_distance = 1000\nfar_player_markers = 1\n')
    const a = sim.join('Alice'), b = sim.join('Bob', { x: 300 }), c = sim.join('Carol', { x: 5000 }), d = sim.join('Dan', { x: 20, world: 2n })
    const prefs = (p, view, max, min, share, reach) => say(sim, p, 'far_player_prefs', byte(view), uvar(max), uvar(min), byte(share), uvar(reach))
    hello(sim, a, 15)
    assert.equal(one(read(sim, a), 'session_config').policy, 0x30)
    sim.run(30)
    assert.equal(sim.take(a).length, 0)
    prefs(a, 1, 0, 0, 1, 0)
    sim.event(72, tag(4, 'player', be64(b.id)), tag(10, 'after', compound(tag(10, 'head', compound(tag(8, 'id', utf('minecraft:iron_helmet')), tag(3, 'count', be(1)))))))
    sim.event(73, tag(4, 'player', be64(b.id)), tag(8, 'action', utf('glide_start')))
    b.flags = 2
    sim.run(20)
    let got = read(sim, a)
    const roster = only(got, 'far_player_roster')[0]
    assert(roster.full)
    assert.deepEqual(roster.added.map(p => [p.name, p.uuid]), [['Bob', [b.id * 11n, b.id * 13n]]])
    const first = only(got, 'far_player_updates')[0]
    assert.equal(first.world, 'minecraft:overworld')
    assert.deepEqual([first.players[0].id, first.players[0].x, first.players[0].pose], [roster.added[0].id, 300, 3])
    assert.deepEqual(first.players[0].gear, [['minecraft:iron_helmet', 1], null, null, null, null, null])
    // Nothing moves, so nothing is sent.
    sim.run(30)
    assert.equal(sim.take(a).length, 0)
    b.x = 310
    b.yaw = 90
    sim.run(10)
    const moved = one(read(sim, a), 'far_player_updates').players[0]
    assert.deepEqual([moved.x, moved.yaw, moved.gear], [310, 64, undefined])
    assert(moved.v[0] > 0)
    // A vehicle comes from the player's saved data.
    sim.entities.set(500n + b.id, cat(byte(10), compound(tag(10, 'RootVehicle', compound(tag(10, 'Entity', compound(tag(8, 'id', utf('minecraft:horse')),
      tag(11, 'UUID', be(4), be(1), be(2), be(3), be(4)), tag(9, 'Pos', byte(6), be(3), ...[310, 63.5, 8].map(v => { const n = Buffer.alloc(8); n.writeDoubleBE(v); return n })),
      tag(9, 'Rotation', byte(5), be(2), Buffer.alloc(8)))))))))
    sim.event(73, tag(4, 'player', be64(b.id)), tag(8, 'action', utf('mount')))
    sim.run(10)
    assert.deepEqual(one(read(sim, a), 'far_player_updates').players[0].mount,
      { type: 'minecraft:horse', uuid: [0x100000002n, 0x300000004n], x: 310, y: 63.5, z: 8, yaw: 0, pitch: 0 })
    // Bob's own client hides Bob.
    hello(sim, b, 15)
    prefs(b, 1, 0, 0, 0, 0)
    sim.run(10)
    got = read(sim, a)
    assert.deepEqual(only(got, 'far_player_roster').at(-1).removed, [roster.added[0].id])
    prefs(b, 1, 0, 0, 1, 100)
    sim.run(20)
    assert.equal(only(read(sim, a), 'far_player_roster').flatMap(r => r.added).length, 0)
    prefs(b, 1, 0, 0, 1, 0)
    prefs(a, 1, 0, 400, 1, 0)
    sim.run(20)
    assert.equal(only(read(sim, a), 'far_player_roster').flatMap(r => r.added).length, 0)
    prefs(a, 0, 0, 0, 1, 0)
    sim.run(20)
    assert.equal(sim.take(a).length, 0)
    // Off by default.
    const quiet = new Sim(), e = quiet.join('E')
    quiet.join('F', { x: 300 })
    hello(quiet, e, 15)
    say(quiet, e, 'far_player_prefs', byte(1), uvar(0), uvar(0), byte(1), uvar(0))
    quiet.run(30)
    assert.deepEqual(read(quiet, e).map(m => m.kind), ['session_config'])
  },

  'DH session config takes the lower limit of both sides'() {
    const sim = new Sim('radius = 100\nrequests_per_second = 8\nbandwidth = 500\n'), p = sim.join('A')
    config(sim, p)
    assert.deepEqual(one(read(sim, p), 'config'), { plan: 2, distance: 100, x: 0, z: 0, bounds: 0, rate: 8, updates: true, updateDistance: 100,
      sync: true, syncDistance: 100, syncRate: 8, bandwidth: 500 })
    // The client may change its settings at any time.
    config(sim, p, { plan: 0, distance: 40, rate: 3, updates: 0, updateDistance: 30, sync: 0, syncDistance: 20, syncRate: 2, bandwidth: 90 })
    assert.deepEqual(one(read(sim, p), 'config'), { plan: 2, distance: 40, x: 0, z: 0, bounds: 0, rate: 3, updates: false, updateDistance: 30,
      sync: false, syncDistance: 20, syncRate: 2, bandwidth: 90 })
    config(sim, p, { plan: 3 })
    assert.equal(one(read(sim, p), 'config').plan, 3)
    ask(sim, p, 1, 0, 0)
    sim.run(3)
    assert.deepEqual(one(read(sim, p), 'error'), { future: 1, code: 2, text: 'Operation is disabled in config.' })
    config(sim, p, { sync: 0 })
    sim.take(p)
    ask(sim, p, 2, 0, 0, { time: 5 })
    sim.run(3)
    assert.equal(one(read(sim, p), 'error').text, 'Operation is disabled in config.')
    // Values outside the protocol's range don't count.
    sim.take(p)
    config(sim, p, { plan: 9 })
    assert.equal(one(read(sim, p), 'config').sync, false)
  },

  'Another DH protocol version ends the session with a reason'() {
    const sim = new Sim(), p = sim.join('A')
    sim.say(p, DH, cat(be(16, 2), be(4, 2), Buffer.alloc(39)))
    assert.deepEqual(one(read(sim, p), 'close'), { reason: 'Incompatible protocol version' })
    config(sim, p)
    assert.equal(sim.take(p).length, 0)
  },

  'Level keys carry the server key and prefix'() {
    const sim = new Sim('level_prefix = "smp-1"\nserver_key = "metro"\n'), p = sim.join('A', { world: 4n })
    sim.chunks = () => land
    sim.say(p, DH, cat(head(3), utf('my:mining/world.1')))
    const level = one(read(sim, p), 'level')
    assert.deepEqual(level, { key: 'my:mining/world.1', server: 'metro', level: 'smp-1@my:miningSworldD1', now: sim.now })
    config(sim, p)
    sim.run(2)
    ask(sim, p, 1, 0, 0, { level: level.level })
    sim.run(60)
    assert.equal(only(read(sim, p), 'response').length, 1)
    for (const other of ['my:miningSworldD1', 'smp-2@my:miningSworldD1', 'smp-1@']) ask(sim, p, 2, 0, 0, { level: other })
    sim.run(20)
    assert.equal(sim.take(p).length, 0)
    sim.event(15, tag(4, 'player', be64(p.id)), tag(11, 'pos', be(3), be(1), be(64), be(1)))
    sim.run(60)
    assert.equal(one(read(sim, p), 'update').level, 'smp-1@my:miningSworldD1')
  },

  'The generation area bounds new terrain and scales in the Nether'() {
    const sim = new Sim('generation_radius = 20\ngeneration_center_x = 80\ngeneration_center_z = -80\n'), p = sim.join('A', { x: 1280, z: -1280 })
    sim.chunks = () => land
    config(sim, p)
    sim.run(2)
    let got = only(read(sim, p), 'config').at(-1)
    assert.deepEqual([got.x, got.z, got.bounds], [80, -80, 20])
    ask(sim, p, 1, 20, -20)
    ask(sim, p, 2, 30, -20)
    sim.run(60)
    got = read(sim, p)
    assert.equal(one(got, 'response').future, 1)
    assert.deepEqual(one(got, 'error'), { future: 2, code: 1, text: 'Section out of allowed bounds' })
    p.world = 2n
    sim.run(2)
    got = one(read(sim, p), 'config')
    assert.deepEqual([got.x, got.z, got.bounds], [10, -10, 20])
  },

  'DH timestamps skip unchanged sections without reading them'() {
    const sim = new Sim('requests_per_second = 20\n'), p = sim.join('A')
    sim.chunks = () => land
    config(sim, p)
    sim.run(2)
    sim.take(p)
    sim.now += 100_000
    const fresh = sim.now
    ask(sim, p, 1, 0, 0, { time: fresh })
    sim.run(3)
    assert.equal(one(read(sim, p), 'response').data, null)
    assert.equal(sim.reads, 0)
    sim.now += 100_000
    sim.edit(1n, 70, 64, 5)
    sim.run(2)
    sim.take(p)
    ask(sim, p, 2, 1, 0, { time: fresh })
    ask(sim, p, 3, 2, 0, { time: fresh })
    sim.run(60)
    const got = only(read(sim, p), 'response')
    assert.deepEqual(got.map(r => [r.future, r.data !== null]).sort(), [[2, true], [3, false]])
    // Coarse sections report as current, and the changed detail 6 section follows as an update.
    ask(sim, p, 4, 0, 0, { time: fresh, detail: 9 })
    ask(sim, p, 5, 0, 0, { detail: 9 })
    ask(sim, p, 6, 0, 0, { detail: 3 })
    sim.run(80)
    const coarse = read(sim, p)
    assert.deepEqual(one(coarse, 'response'), { future: 4, data: null })
    assert.equal(only(coarse, 'update').length, 1)
    assert.deepEqual(only(coarse, 'error').map(e => [e.future, e.code]).sort(), [[5, 3], [6, 2]])
  },

  'Every DH player in range gets an update, and nobody else'() {
    const sim = new Sim('radius = 32\nupdate_seconds = 1\n')
    sim.chunks = () => land
    const near = [sim.join('A'), sim.join('B', { x: 200 }), sim.join('C', { x: -200 })]
    const others = { far: sim.join('D', { x: 5000 }), nether: sim.join('E', { world: 2n }), off: sim.join('F'), plain: sim.join('G'), closed: sim.join('H') }
    for (const p of [...near, others.far, others.nether, others.closed]) config(sim, p)
    config(sim, others.off, { updates: 0 })
    sim.say(others.closed, DH, cat(head(1), utf('bye')))
    sim.run(3)
    for (const p of [...near, ...Object.values(others)]) sim.take(p)
    const reads = sim.reads
    sim.edit(1n, 8, 64, 8)
    sim.run(120)
    for (const p of near) {
      const got = read(sim, p)
      assert.equal(one(got, 'update').level, 'minecraft:overworld')
      assert.equal(only(got, 'split').length, 1)
    }
    for (const [name, p] of Object.entries(others)) assert.equal(sim.take(p).length, 0, name)
    // One copy of the terrain served all three.
    assert.equal(sim.reads - reads, 16)
  },

  'DH sections compress with LZ4 and decode to the same data'() {
    const get = settings => {
      const sim = new Sim(settings), p = sim.join('A')
      sim.chunks = () => land
      config(sim, p)
      sim.run(2)
      sim.take(p)
      ask(sim, p, 1, 0, 0)
      sim.run(100)
      const got = read(sim, p)
      one(got, 'response')
      return cat(...only(got, 'split').map(s => s.bytes))
    }
    const raw = get('compression = 0\n'), small = get('compression = 1\n')
    assert(small.length * 2 < raw.length, `${small.length} of ${raw.length}`)
    assert.equal(raw.at(-20), 0)
    assert.equal(small.at(-20), 1)
    let at = 12, plain = [small.subarray(0, 12)]
    for (let i = 0; i < 8; i++) {
      const n = small.readUInt32BE(at), out = lz4(small.subarray(at + 4, at + 4 + n))
      plain.push(be(out.length), out)
      at += 4 + n
    }
    plain = cat(...plain, small.subarray(at))
    plain[plain.length - 20] = 0
    assert.deepEqual(plain.subarray(0, -16), raw.subarray(0, -16))
    writeFileSync('build/lz4.bin', small)
  },

  'Terrain that keeps changing still reaches a DH client with a low bandwidth limit'() {
    const sim = new Sim('requests_per_second = 20\nslices_per_tick = 96\nupdate_seconds = 1\n'), p = sim.join('A')
    sim.chunks = () => land
    config(sim, p, { bandwidth: 20 })
    sim.run(2)
    for (let i = 0; i < 4; i++) ask(sim, p, i, i, 0)
    // Flowing water next to every section, far faster than one of them is sent.
    for (let t = 0; t < 600; t++) { for (let i = 0; i < 4; i++) sim.edit(1n, i * 64 + 5, 62, 5); sim.run(1) }
    const got = read(sim, p)
    assert.deepEqual(only(got, 'response').map(r => r.future).sort(), [0, 1, 2, 3])
    assert(sim.reads < 16 * 30, `${sim.reads} chunk reads`)
  },

  'A DH client may ask again for a chunk that is out of reach'() {
    const sim = new Sim(), p = sim.join('A')
    sim.chunks = () => land
    sim.elsewhere = x => x === 2
    config(sim, p)
    ask(sim, p, 1, 0, 0)
    sim.run(40)
    assert.equal(one(read(sim, p), 'error').code, 0)
    sim.elsewhere = null
    ask(sim, p, 2, 0, 0)
    sim.run(60)
    assert.equal(one(read(sim, p), 'response').future, 2)
  },

  'DH bandwidth limits spread a section over time'() {
    const time = (settings, change) => {
      const sim = new Sim(settings), p = sim.join('A')
      sim.chunks = () => land
      config(sim, p, change)
      sim.run(2)
      ask(sim, p, 1, 0, 0)
      sim.run(600)
      const got = read(sim, p), bytes = only(got, 'split').reduce((n, s) => n + s.bytes.length, 0)
      one(got, 'response')
      assert.equal(only(got, 'split').filter(s => s.first).length, 1)
      const ticks = got.filter(m => m.kind === 'split').map(m => Number(m.tick))
      return [bytes, ticks.at(-1) - ticks[0]]
    }
    assert.equal(time('')[1], 0)
    for (const [settings, change] of [['bandwidth = 50\n'], ['total_bandwidth = 50\n'], ['', { bandwidth: 50 }]]) {
      const [bytes, ticks] = time(settings, change)
      const expected = bytes / 50_000 * 20
      assert(ticks > expected * 0.8 && ticks < expected * 1.3 + 2, `${bytes} bytes in ${ticks} ticks with ${settings}`)
    }
  },

  'One DH player, one Voxy player and one plain player share a server'() {
    const sim = new Sim('requests_per_second = 4\nupdate_seconds = 1\n')
    sim.chunks = () => land
    const d = sim.join('Dh'), v = sim.join('Voxy'), plain = sim.join('Plain')
    config(sim, d)
    hello(sim, v)
    sim.run(2)
    sim.take(d)
    sim.take(v)
    // The section covers chunks 0 to 3. Reading them for DH also answers the Voxy player.
    ask(sim, d, 1, 0, 0)
    sim.run(60)
    assert.equal(only(read(sim, d), 'response').length, 1)
    assert.equal(sim.reads, 16)
    want(sim, v, Array.from({ length: 16 }, (_, i) => [i >> 2, i & 3]))
    sim.run(3)
    const shared = only(read(sim, v), 'voxel_column')
    assert.equal(shared.length, 16)
    assert.equal(sim.reads, 16)
    matches(shared[5].body)
    // Both at once: neither starves.
    ask(sim, d, 2, 4, 4)
    want(sim, v, Array.from({ length: 64 }, (_, i) => [-10 - (i >> 3), i & 7]))
    sim.run(40)
    assert.equal(only(read(sim, d), 'response').length, 1)
    assert.equal(only(read(sim, v), 'voxel_column').length, 64)
    sim.edit(1n, 3, 64, 3)
    sim.run(100)
    assert.equal(only(read(sim, d), 'update').length, 1)
    assert.deepEqual(one(read(sim, v), 'dirty_columns'), [[0, 0]])
    assert.equal(sim.take(plain).length, 0)
    // One client may use both mods.
    config(sim, v)
    sim.run(2)
    assert.equal(one(read(sim, v), 'config').rate, 4)
    // Leaving stops everything.
    want(sim, v, Array.from({ length: 64 }, (_, i) => [-30 - (i >> 3), i & 7]))
    sim.players.delete(v.id)
    sim.players.delete(d.id)
    const reads = sim.reads
    sim.run(200)
    assert.equal(sim.reads, reads)
    assert.equal([...sim.tasks.values()].filter(t => t.owner !== 0).length, 0)
  },

  'distant_horizons = 0 leaves the channel alone'() {
    const sim = new Sim('distant_horizons = 0\n')
    assert(!sim.channels.has(DH))
    assert.equal(sim.channels.size, 13)
  }
}

const CALCITE_STOPPING = 43

// A reader for the LZ4 frames that the client's library accepts.
function lz4(b) {
  assert.equal(b.readUInt32LE(), 0x184d2204)
  const out = []
  let at = 7
  for (let n; (n = b.readUInt32LE(at)); at += n & 0x7fffffff) {
    at += 4
    const block = b.subarray(at, at + (n & 0x7fffffff)), start = out.length
    if (n >>> 31) { out.push(...block); continue }
    for (let i = 0; i < block.length;) {
      const token = block[i++]
      let run = token >> 4, copy = token & 15
      if (run === 15) for (let v = 255; v === 255;) run += v = block[i++]
      for (; run--;) out.push(block[i++])
      if (i === block.length) break
      const from = out.length - block.readUInt16LE(i)
      i += 2
      if (copy === 15) for (let v = 255; v === 255;) copy += v = block[i++]
      assert(from >= start)
      for (let k = 0; k < copy + 4; k++) out.push(out[from + k])
    }
  }
  assert.equal(at + 4, b.length)
  return Buffer.from(out)
}

// Verify.java and VerifyLss.java decode samples of every message with the clients' own classes.
rmSync('build/messages', { recursive: true, force: true })
mkdirSync('build/messages', { recursive: true })
const samples = new Map()
Sim.sent = (name, b) => {
  const type = name === DH ? 'dh_' + (b.readUInt16BE(2)) : name.slice(4), seen = samples.get(type) ?? samples.set(type, new Set()).get(type)
  const key = b.length + b.subarray(0, 64).toString('hex')
  if (seen.has(key) || seen.size === 20) return
  seen.add(key)
  writeFileSync(`build/messages/${type}.${seen.size}`, b)
}

const chosen = process.argv.slice(2).find(a => !a.startsWith('--')) ?? ''
let failed = 0
for (const [name, run] of Object.entries(tests)) {
  if (!name.includes(chosen)) continue
  try {
    run()
    console.log(name)
  } catch (e) {
    failed++
    console.log(`FAILED ${name}\n${e.stack.split('\n').filter(l => !/node:/.test(l)).slice(0, 14).join('\n')}`)
  }
}
process.exitCode = failed ? 1 : 0
