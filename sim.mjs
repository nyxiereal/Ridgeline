// A small Calcite for the tests: players, worlds, chunks, tasks, files and saved data around one plugin.
import assert from 'node:assert/strict'
import { readFileSync } from 'node:fs'
import { be, byte, compound, palette, tag, utf } from './nbt.mjs'

const module = await WebAssembly.compile(readFileSync('build/ridgeline.wasm'))
const CURRENT = 9n << 56n
const EVENT = 0, TASK = 2, MESSAGE = 3, ASYNC = 6
const MISSING_CAPABILITY = -7, NOT_FOUND = -9, PENDING = -18, BUDGET = -15, OUT_OF_REGION = -11

// Builds a saved chunk from a function that names the block at each position.
export function chunk({ block = () => 'minecraft:air', biome = () => 'minecraft:plains', sky = () => 15, lamp = () => 0,
  low = -4, high = 19, x = 0, z = 0 } = {}) {
  const pack = (values, least) => {
    const names = [...new Set(values)], bits = Math.max(least, Math.ceil(Math.log2(names.length)))
    if (names.length === 1) return [names]
    const per = Math.floor(64 / bits), data = Buffer.alloc(Math.ceil(values.length / per) * 8), words = Array(data.length / 8).fill(0n)
    values.forEach((v, i) => { words[Math.floor(i / per)] |= BigInt(names.indexOf(v)) << BigInt(i % per * bits) })
    words.forEach((w, i) => data.writeBigUInt64BE(w, i * 8))
    return [names, data]
  }
  const state = name => {
    const [, id, rest] = name.match(/^([^[]+)(?:\[(.*)\])?$/)
    return rest ? compound(tag(8, 'id', utf(id)), tag(10, 'properties', compound(...rest.split(',').reverse()
      .map(p => tag(8, p.split('=')[0], utf(p.split('=')[1])))))) : compound(tag(8, '', utf(id)))
  }
  const nibbles = (y, f) => {
    const out = Buffer.alloc(2048)
    for (let i = 0; i < 4096; i++) out[i >> 1] |= f(i & 15, y * 16 + (i >> 8), i >> 4 & 15) << (i & 1) * 4
    return out
  }
  const sections = []
  for (let y = low; y <= high; y++) {
    const at = f => Array.from({ length: 4096 }, (_, i) => f(i & 15, y * 16 + (i >> 8), i >> 4 & 15))
    const [blocks, data] = pack(at(block), 4), [biomes, grid] = pack(at(biome), 1)
    sections.push(compound(tag(1, 'Y', byte(y & 255)), palette('block_states', 10, blocks.map(state), data),
      palette('biomes', 8, biomes.map(utf), grid), tag(7, 'SkyLight', be(2048), nibbles(y, sky)),
      tag(7, 'BlockLight', be(2048), nibbles(y, lamp))))
  }
  return tag(10, '', compound(tag(3, 'yPos', be(low)), tag(3, 'xPos', be(x)), tag(3, 'zPos', be(z)),
    tag(9, 'sections', byte(10), be(sections.length), ...sections)))
}

export class Sim {
  // Called with every message the plugin sends.
  get sent() { return Sim.sent }

  constructor(settings = '', { audit = true, saved = new Map(), files = new Map(), now = 1_800_000_000_000 } = {}) {
    Object.assign(this, { settings, audit, saved, files, now })
    this.worlds = new Map([[1n, 'minecraft:overworld'], [2n, 'minecraft:the_nether'], [3n, 'minecraft:the_end'],
      [4n, 'my:mining/world.1']])
    this.players = new Map()
    this.chunks = () => null
    this.pending = new Set() // Chunk keys that still have to generate.
    this.tickets = []
    this.tasks = new Map()
    this.queue = []
    this.changes = new Map()
    this.reads = 0
    this.ticks = 100n
    this.next = 1000n
    this.entities = new Map()
    this.session = new Map() // Records that last until the server stops.
    this.start()
  }

  // After a fault Calcite makes a new instance and doesn't load it. Tasks and records stay.
  fault() { this.wasm = new WebAssembly.Instance(module, { calcite_v1: this.host() }).exports }

  reload() {
    this.wasm.calcite_v1_on_unload(0n)
    this.start()
  }

  start() {
    this.tasks.clear()
    this.queue.length = 0
    this.fault()
    this.events = new Set()
    this.channels = new Set()
    assert.equal(this.wasm.calcite_v1_on_load(0n), 0)
  }

  memory(at, n) { return Buffer.from(this.wasm.memory.buffer, at, n) }
  text(at, n) { return this.memory(at, n).toString() }

  host() {
    const u64 = (at, v) => { this.memory(at, 8).writeBigInt64LE(BigInt.asIntN(64, BigInt(v))); return 0 }
    const player = id => this.players.get(id)
    return {
      log: (ctx, level, p, n) => { (this.log ??= []).push(this.text(p, n)) },
      server_tick: (ctx, out) => u64(out, this.ticks),
      server_now_millis: (ctx, out) => u64(out, this.now),
      config_write_default: () => 0,
      config_read: (ctx, p) => this.memory(p, 8192).write(this.settings),
      event_subscribe: (ctx, event) => { this.events.add(event); return 0 },
      event_cancelled: () => 0,
      channel_register: (ctx, p, n, states) => { assert.equal(states, 16); this.channels.add(this.text(p, n)); return 0 },
      invocation_input: (ctx, p, cap) => {
        if (this.input.length <= cap) this.input.copy(this.memory(p, cap))
        return this.input.length
      },
      custom_payload_channel: (ctx, p, cap) => this.memory(p, cap).write(this.channel),
      connection_player: (ctx, conn, out) => (assert.equal(conn, CURRENT), u64(out, this.sender)),
      player_connection: (ctx, id, out) => player(id) ? u64(out, 100n + id) : NOT_FOUND,
      custom_payload_send: (ctx, conn, p, n, data, size) => {
        const to = player(conn === CURRENT ? this.sender : conn - 100n), name = this.text(p, n)
        if (!to) return NOT_FOUND
        assert(this.channels.has(name), name)
        assert(size <= 1 << 20, 'Calcite refuses payloads over 1 MiB')
        this.sent?.(name, this.memory(data, size))
        to.got.push([name, Buffer.from(this.memory(data, size)), this.ticks])
        return 0
      },
      server_players: (ctx, p, cap) => {
        const list = [...this.players.values()], size = list.length * 88
        if (size > cap) return size
        list.forEach((o, i) => {
          const b = this.memory(p + i * 88, 88)
          b.fill(0)
          b.writeBigUInt64LE(o.id, 0); b.writeBigUInt64LE(o.world, 8)
          b.writeBigUInt64LE(o.id * 11n, 16); b.writeBigUInt64LE(o.id * 13n, 24)
          b.writeDoubleLE(o.x, 32); b.writeDoubleLE(64, 40); b.writeDoubleLE(o.z, 48)
          b.writeUInt32LE(o.mode ?? 0, 56); b.writeUInt32LE(o.name.length, 64); b.write(o.name, 68)
        })
        return size
      },
      player_location: (ctx, id, p, n) => {
        const o = player(id), b = this.memory(p, n)
        if (!o) return NOT_FOUND
        b.fill(0)
        b.writeBigUInt64LE(o.world, 0); b.writeDoubleLE(o.x, 8); b.writeDoubleLE(64, 16); b.writeDoubleLE(o.z, 24)
        return n
      },
      player_entity: (ctx, id, out) => player(id) ? u64(out, 500n + id) : NOT_FOUND,
      entity_snapshot: (ctx, entity, p, n) => {
        const o = player(entity - 500n), b = this.memory(p, n)
        if (!o) return NOT_FOUND
        b.fill(0)
        b.writeDoubleLE(o.x, 32); b.writeDoubleLE(o.y ?? 64, 40); b.writeDoubleLE(o.z, 48)
        b.writeFloatLE(o.yaw ?? 0, 80); b.writeFloatLE(o.pitch ?? 0, 84); b.writeFloatLE(o.health ?? 20, 88)
        b.writeUInt32LE(o.flags ?? 0, 92)
        return n
      },
      entity_nbt_read: (ctx, entity, p, cap) => {
        const data = this.entities.get(entity)
        return data ? data.copy(this.memory(p, cap)) : NOT_FOUND
      },
      world_by_name: (ctx, p, n, out) => {
        for (const [id, name] of this.worlds) if (name === this.text(p, n)) return u64(out, id)
        return NOT_FOUND
      },
      world_name: (ctx, id, p, cap) => this.worlds.has(id) ? this.memory(p, cap).write(this.worlds.get(id)) : NOT_FOUND,
      world_changes_watch: () => this.audit ? 0 : MISSING_CAPABILITY,
      world_changes_read: (ctx, id, from, most, p, cap) => {
        if (!this.worlds.has(id)) return NOT_FOUND
        const log = this.changes.get(id) ?? { rows: [], missed: 0 }
        const first = Number(from), rows = log.rows.slice(first, first + most), b = this.memory(p, cap)
        b.fill(0, 0, 40 + rows.length * 56)
        b.writeBigInt64LE(BigInt(first + rows.length), 0); b.writeBigInt64LE(BigInt(first), 8)
        b.writeBigInt64LE(BigInt(log.missed), 16); b.writeInt32LE(rows.length, 32)
        log.missed = 0
        rows.forEach((at, i) => at.forEach((v, k) => b.writeInt32LE(v, 40 + 56 * i + 8 + 4 * k)))
        return 40 + rows.length * 56
      },
      data_read: (ctx, owner, key, life, p, n, out, cap) => {
        const v = life ? this.session.get(`${owner}:${key}:${this.text(p, n)}`) : this.saved?.get(this.text(p, n))
        return !this.saved ? MISSING_CAPABILITY : v ? v.copy(this.memory(out, cap)) : NOT_FOUND
      },
      data_write: (ctx, owner, key, life, p, n, data, size) => {
        if (!this.saved) return MISSING_CAPABILITY
        const bytes = Buffer.from(this.memory(data, size))
        if (life) this.session.set(`${owner}:${key}:${this.text(p, n)}`, bytes)
        else this.saved.set(this.text(p, n), bytes)
        return 0
      },
      data_remove: (ctx, owner, key, life, p, n) => this.session.delete(`${owner}:${key}:${this.text(p, n)}`) ? 0 : NOT_FOUND,
      terrain_top_y: (ctx, world, x, z, map, out) => {
        this.memory(out, 4).writeInt32LE(64)
        return this.pending.has(`${world}:${x >> 4}:${z >> 4}`) ? PENDING : 0
      },
      terrain_request: (ctx, world, x, z) => {
        if (this.tickets.length >= (this.most ?? Infinity)) return BUDGET
        this.tickets.push([world, x >> 4, z >> 4])
        return 0
      },
      chunk_at: (ctx, world, x, z, out) => { if (this.elsewhere?.(x, z)) return OUT_OF_REGION; this.reading = [world, x, z]; return u64(out, 8) },
      chunk_nbt_read: (ctx, handle, out) => {
        this.data = this.chunks(...this.reading)
        this.reads++
        return this.data ? u64(out, 9) : NOT_FOUND
      },
      scratch_read: (ctx, handle, offset, len, p, cap) => this.data.copy(this.memory(p, cap)),
      scratch_free: () => 0,
      async_file: (ctx, op, p, n, data, size, callback, out) => {
        const path = this.text(p, n), id = this.next++
        ;(this.operations ??= []).push([op, path])
        if (op === 1) this.files.set(path, Buffer.from(this.memory(data, size)))
        if (op === 3) this.files.delete(path)
        const found = this.files.get(path)
        u64(out, id)
        if (callback !== 0xffffffff && callback !== -1)
          this.queue.push({ at: this.ticks + 1n, kind: ASYNC, target: BigInt(callback >>> 0), data: be64(id, 'LE'), id,
            result: Buffer.concat([byte(10), compound(tag(1, 'ok', byte(op !== 0 || found ? 1 : 0)),
              tag(7, 'data', be(op === 0 && found ? found.length : 0), op === 0 && found ? found : Buffer.alloc(0)))]) })
        return 0
      },
      async_result: (ctx, op, p, cap) => {
        assert.equal(op, this.result[0])
        if (this.result[1].length <= cap) this.result[1].copy(this.memory(p, cap))
        return this.result[1].length
      },
      message_send: (ctx, target, key, id, p, n) => {
        this.queue.push({ at: this.ticks + 1n, kind: MESSAGE, target: BigInt(id), data: Buffer.from(this.memory(p, n)), player: key })
        return 0
      },
      task_schedule: (ctx, owner, key, delay, period, target, p, n, out) => {
        const id = this.next++
        this.tasks.set(id, { owner, key, at: this.ticks + BigInt(delay), period: BigInt(period), target: BigInt(target >>> 0),
          data: Buffer.from(this.memory(p, n)) })
        return u64(out, id)
      },
      task_cancel: (ctx, id) => { this.tasks.delete(id); return 0 }
    }
  }

  call(kind, target, data) {
    this.input = data
    assert.equal(this.wasm.calcite_v1_on_call(target ? 2n : 1n, kind, target, data.length), 0)
  }

  join(name, { world = 1n, x = 8, z = 8 } = {}) {
    const id = BigInt(this.players.size + 1) + (this.joined = (this.joined ?? 0n) + 10n)
    const player = { id, name, world, x, z, got: [] }
    this.players.set(id, player)
    return player
  }

  // Everything a player received on one channel, or on all of them, since the last call.
  take(player, channel) {
    const mine = player.got.filter(([name]) => !channel || name === channel)
    player.got = player.got.filter(([name]) => channel && name !== channel)
    return mine
  }

  say(player, channel, data) {
    this.sender = player.id
    this.channel = channel
    this.call(MESSAGE, 0n, data)
  }

  event(id, ...fields) { this.call(EVENT, BigInt(id), Buffer.concat([byte(10), compound(...fields)])) }

  edit(world, x, y, z) {
    if (!this.changes.has(world)) this.changes.set(world, { rows: [], missed: 0 })
    this.changes.get(world).rows.push([x, y, z])
  }

  run(ticks = 1) {
    while (ticks--) {
      this.ticks++
      this.now += 50
      for (const [id, t] of [...this.tasks]) {
        if (t.at > this.ticks || !this.tasks.has(id)) continue
        if (t.period) t.at = this.ticks + t.period
        else this.tasks.delete(id)
        if (t.owner !== 0 && !this.players.has(t.key)) this.tasks.delete(id)
        else this.call(TASK, t.target, t.data)
      }
      for (const m of this.queue.splice(0)) {
        if (m.at > this.ticks) this.queue.push(m)
        else if (m.kind === ASYNC) {
          this.result = [m.id, m.result]
          this.call(ASYNC, m.target, m.data)
        } else if (this.players.has(m.player)) this.call(MESSAGE, m.target, m.data)
      }
    }
  }
}

export function be64(v, order = 'BE') {
  const b = Buffer.alloc(8)
  b[`writeBigInt64${order}`](BigInt.asIntN(64, BigInt(v)))
  return b
}
