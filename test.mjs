import assert from 'node:assert/strict'
import { execFileSync } from 'node:child_process'
import { deflateSync, gzipSync, zstdDecompressSync } from 'node:zlib'
import { existsSync, mkdirSync, mkdtempSync, readFileSync, rmSync, writeFileSync } from 'node:fs'

const channel = 'distant_horizons:msg'
let world = 'minecraft:overworld'
const worldId = () => world.endsWith('overworld') ? 1n : world.endsWith('nether') ? 2n : 3n
const current = 9n << 56n
const memory = (ptr, n) => Buffer.from(wasm.memory.buffer, ptr, n)
let input, job, pending = false, tick = 100n, samples = 0
const sent = [], tasks = [], tickets = []
const be = (value, n = 4) => {
  const b = Buffer.alloc(n)
  b.writeUIntBE(value >>> 0, 0, n)
  return b
}
const byte = value => be(value, 1)
const utf = s => Buffer.concat([be(s.length, 2), Buffer.from(s)])
const tag = (type, key, ...values) => Buffer.concat([byte(type), utf(key), ...values])
const compound = (...values) => Buffer.concat([...values, byte(0)])
const palette = (name, type, names, data) => tag(10, name, compound(
  tag(9, 'palette', byte(type), be(names.length), ...names),
  ...(data ? [tag(12, 'data', be(data.length / 8), data)] : [])))
const air = palette('block_states', 8, [utf('minecraft:air')])
const biome = palette('biomes', 8, [utf('minecraft:desert')])
const terrain = palette('block_states', 10, [
  compound(tag(8, '', utf('minecraft:stone'))),
  compound(tag(8, 'id', utf('minecraft:oak_log')), tag(10, 'properties',
    compound(tag(8, 'axis', utf('x')))))], Buffer.alloc(2048, 0x10))
const section = y => compound(tag(1, 'Y', byte(y & 255)),
  y === -4 ? terrain : air, biome,
  tag(7, 'SkyLight', be(2048), Buffer.alloc(2048, 255)),
  tag(7, 'BlockLight', be(2048), Buffer.alloc(2048, y === -4 ? 0x33 : 0)))
const snapshot = tag(10, '', compound(tag(3, 'yPos', be(-4)), tag(9, 'sections',
  byte(10), be(24), ...Array.from({ length: 24 }, (_, i) => section(i - 4)))))
let data = snapshot, settings = ''

const flight = 0x464c5954n
const missingCapability = -7
let scheduled = 0
const host = {
  log() {},
  server_players() { return 0 },
  async_file() { return -1 },
  async_result() { return -1 },
  channel_register(ctx, p, n, mask) {
    const name = memory(p, n).toString()
    assert(name === channel || name.startsWith('lss:'))
    assert.equal(mask, 16)
    return 0
  },
  custom_payload_channel(ctx, p) { return memory(p, channel.length).write(channel) },
  // Without the optional grants the plugin relies on events and forgets its record on restart.
  data_read() { return missingCapability },
  data_write() { return missingCapability },
  world_changes_watch() { return missingCapability },
  world_changes_read() { return missingCapability },
  player_entity() { return -1 },
  entity_snapshot() { return -1 },
  entity_nbt_read() { return -1 },
  invocation_input(ctx, p, n) {
    assert.equal(n, input.length)
    return input.copy(memory(p, n))
  },
  custom_payload_send(ctx, con, p, n, data, size) {
    assert.equal(memory(p, n).toString(), channel)
    assert.equal(con, ctx === 1n ? current : 12n)
    sent.push(Buffer.from(memory(data, size)))
    return 0
  },
  connection_player(ctx, con, out) {
    assert.equal(con, current)
    memory(out, 8).writeBigUInt64LE(7n)
  },
  player_connection(ctx, player, out) {
    assert.equal(player, 7n)
    memory(out, 8).writeBigUInt64LE(12n)
  },
  message_send(ctx, target, key, id, p, n) {
    assert.equal(target, 1)
    assert.equal(key, 7n)
    job = [Buffer.from(memory(p, n)), BigInt(id)]
  },
  player_location(ctx, player, out, n) {
    memory(out, n).fill(0).writeBigUInt64LE(worldId())
    return n
  },
  world_by_name(ctx, p, n, out) {
    const name = memory(p, n).toString()
    // The plugin looks up the three vanilla dimensions as it starts.
    const vanilla = ['minecraft:overworld', 'minecraft:the_nether', 'minecraft:the_end'].indexOf(name)
    if (vanilla < 0) assert.equal(name, world)
    memory(out, 8).writeBigUInt64LE(vanilla < 0 ? worldId() : BigInt(vanilla + 1))
  },
  server_now_millis(ctx, out) { memory(out, 8).writeBigUInt64LE(1234567890n) },
  server_tick(ctx, out) { memory(out, 8).writeBigUInt64LE(tick) },
  terrain_top_y(ctx, level, x, z, map, out) {
    samples++
    assert.equal(map, 1)
    assert((x >= -64 && x < 0 || x >= 64 && x < 192) && z >= 64 && z < 128)
    memory(out, 4).writeInt32LE(z + x)
    return pending ? -18 : 0
  },
  config_write_default() {},
  config_read(ctx, p, n) { return memory(p, n).write(settings) },
  event_subscribe() {},
  event_cancelled() { return 0 },
  world_name(ctx, level, p, n) { return memory(p, n).write(world) },
  terrain_request(ctx, level, x, z) { tickets.push([x, z]) },
  chunk_at(ctx, level, x, z, p) { memory(p, 8).writeBigUInt64LE(8n) },
  chunk_nbt_read(ctx, handle, p) { memory(p, 8).writeBigUInt64LE(9n) },
  scratch_read(ctx, handle, offset, len, p, cap) { return data.copy(memory(p, cap)) },
  scratch_free() {},
  task_schedule(ctx, owner, player, delay, period, id, p, n, out) {
    if (owner === 0) {
      assert.deepEqual([player, delay, BigInt(id)], [0n, 1, flight])
      scheduled = period
      return 0
    }
    assert.equal(player, 7n)
    tasks.push([Buffer.from(memory(p, n)), BigInt(id), 2])
    memory(out, 8).writeBigUInt64LE(11n)
  },
  task_cancel() { tasks.length = 0 }
}
const module = await WebAssembly.compile(readFileSync('build/ridgeline.wasm'))
const instantiate = () => new WebAssembly.Instance(module, { calcite_v1: host }).exports
let wasm = instantiate()
assert.equal(wasm.calcite_v1_on_load(0n), 0)
function call(data, target = 0n, kind = 3) {
  input = data
  assert.equal(wasm.calcite_v1_on_call(target ? 2n : 1n, kind, target, data.length), 0)
}
// DH 3.4.1's defaults, with the distances raised past the plugin's limits.
const config = Buffer.concat([be(0x110004), byte(0), be(4096), be(0), be(0), be(0), be(100),
  byte(1), be(4096), byte(1), be(4096), be(100), be(0)])
call(config)
assert.equal(sent[0].length, 43)
assert.equal(sent[0][4], 2)
writeFileSync('build/config.bin', sent.shift())
const level = Buffer.concat([Buffer.from([0, world.length]), Buffer.from(world)])
call(Buffer.concat([Buffer.from('00110003', 'hex'), level]))
assert.equal(sent[0].readUInt32BE(), 0x110002)
writeFileSync('build/level.bin', sent.shift())
const request = Buffer.concat([Buffer.from('0011000712345678', 'hex'), level,
  Buffer.from('0000001fffffff0600', 'hex')])
for (let i = 0; i < request.length; i++) call(request.subarray(0, i))
assert.equal(job, undefined)
assert.equal(sent.length, 0)
call(request)
call(...job)
function run() {
  let left = 640
  while (tasks.length) {
    assert(--left > 0)
    tick++
    call(...tasks.shift())
  }
}
pending = true
call(...tasks.shift())
assert.equal(tickets.length, 4)
pending = false
run()
const split = sent.shift()
assert.equal(split.readUInt32BE(), 0x11000a)
assert.equal(split.readUInt32BE(8), split.length - 13)
assert.equal(split.at(-1), 1)
assert.equal(split.readUInt32BE(4), 0x12345678)
assert(split.includes('minecraft:desert_DH-BSW_minecraft:oak_log_STATE_{axis:x}'))
assert.equal(sent[0].toString('hex'), '0011000812345678011234567800000000')
writeFileSync('build/split.bin', split)
writeFileSync('build/response.bin', sent.shift())
const before = samples
call(request)
call(...job)
run()
assert.deepEqual(sent.shift(), split)
sent.shift()
assert.equal(samples, before)
const sync = Buffer.concat([request.subarray(0,-1), byte(1), Buffer.alloc(8,1)])
call(sync)
call(...job)
run()
assert.equal(sent.shift().toString('hex'), '001100081234567800')
const event = Buffer.concat([byte(10), compound(tag(4, 'player', be(0), be(7)),
  tag(11, 'pos', be(3), be(-1), be(64), be(65)))])
call(event, 15n, 0)
run()
assert.equal(sent.shift().readUInt32BE(), 0x11000a)
writeFileSync('build/update.bin',sent.shift())
world = 'minecraft:the_nether'
const nether = Buffer.concat([request.subarray(0,8), utf(world), request.subarray(-9)])
call(nether)
call(...job)
call(Buffer.from('0011000512345678','hex'))
call(...job)
assert.equal(tasks.length,0)
assert.equal(sent.length,0)
call(nether)
call(...job)
run()
assert.equal(sent.shift().readUInt32BE(),0x11000a)
sent.shift()
tick += 20n
world = 'minecraft:the_end'
const end = Buffer.concat([request.subarray(0,8), utf(world), request.subarray(-9)])
data = snapshot.subarray(0, 100)
call(end)
call(...job)
run()
assert.equal(sent.shift().readUInt32BE(),0x110006)
pending = true
settings = 'generation = 0\n'
call(end)
call(...job)
run()
assert.equal(tickets.length,4)
assert.equal(sent.shift().readUInt32BE(),0x110006)
console.log('WASM terrain, generation, cache, sync, updates, cancellation and bounds passed')
tick += 20n
pending = false
settings = 'requests_per_second = 1\n'
call(end)
call(...job)
const extra = Buffer.from(end)
extra.writeUInt32BE(9,4)
call(extra)
call(...job)
assert.equal(sent[0].readUInt32BE(),0x110006)
assert.equal(sent.shift().readUInt32BE(8),0)
call(Buffer.from('001100010000','hex'))
call(...job)
assert.equal(tasks.length,0)
tick += 20n
settings = ''
const glass = palette('block_states', 8, [utf('minecraft:red_stained_glass')])
const beacon = compound(tag(8,'id',utf('minecraft:beacon')),tag(3,'Levels',be(3)),
  tag(3,'x',be(-1)),tag(3,'y',be(5)),tag(3,'z',be(64)))
data = tag(10,'',compound(tag(9,'block_entities',byte(10),be(1),beacon),
  tag(3,'yPos',be(-4)),tag(9,'sections',byte(10),be(24),...Array.from({length:24},(_,i)=>
    compound(tag(1,'Y',byte((i-4)&255)), i===6 ? glass : i%2 ? air : terrain,biome)))))
call(end)
call(...job)
run()
const chunks=[]
while(sent[0][3]===10){
  const piece=sent.shift()
  assert.equal(piece.at(-1),chunks.length===0?1:0)
  assert.equal(piece.length,piece.readUInt32BE(8)+13)
  chunks.push(piece.subarray(12,-1))
}
assert(chunks.length>1)
writeFileSync('build/multi.bin',Buffer.concat(chunks))
const beams=sent.shift()
assert.equal(beams.readUInt32BE(13),1)
assert.equal(beams.readUInt32BE(beams.length-4),0xffb02e26)
writeFileSync('build/beacon.bin',beams)
settings = 'anti_xray = 1\n'
tick += 20n
call(end)
call(...job)
run()
const masked = sent.shift()
assert(masked.includes('minecraft:stone'))
assert(!masked.includes('stained_glass'))
assert.equal(sent.shift().readUInt32BE(13),0)
settings = ''
console.log('Rate limits, session close, multi-packet transfer and beacon metadata passed')

// A newer request that wakes up first must yield to the older one.
tick += 20n
data = snapshot
world = 'minecraft:overworld'
const requestAt = (x, id) => {
  const b = Buffer.from(request)
  b.writeUInt32BE(id,4)
  b.writeBigUInt64BE((1n<<36n) | (BigInt(x)<<8n) | 6n, b.length-9)
  call(b)
  call(...job)
}
requestAt(1, 21)
requestAt(2, 22)
const initial = samples
call(...tasks.pop())
assert.equal(samples,initial)
run()
assert.deepEqual(sent.filter(b=>b[3]===8).map(b=>b.readUInt32BE(4)),[21,22])
console.log('FIFO order passed')
sent.length = 0

// Closing ended the session, so the client announces its settings again.
call(config)
assert.equal(sent.shift()[3], 4)
const explosion = Buffer.concat([byte(10), compound(tag(4, 'world', be(0), be(1)),
  tag(9, 'blocks', byte(11), be(2), be(3), be(125), be(65), be(66),
    be(3), be(131), be(65), be(69)))])
call(explosion, 30n, 0)
run()
assert.equal(sent.filter(b => b[3] === 9).length, 2)
sent.length = 0

tick += 20n
world = 'test.example:peaks/south'
const key = 'testDexample:peaksSsouth'
call(Buffer.concat([Buffer.from('00110003','hex'), utf(world)]))
assert(sent.shift().includes(key))
const mixedBiomes = palette('biomes', 8, [utf('minecraft:desert'), utf('minecraft:plains')],
  Buffer.alloc(8, 0xaa))
data = tag(10, '', compound(tag(3, 'yPos', be(0)), tag(9, 'sections', byte(10), be(2),
  compound(tag(1,'Y',byte(0)), terrain, mixedBiomes),
  compound(tag(1,'Y',byte(1)), tag(7, 'SkyLight', be(2048), Buffer.alloc(2048, 0x77))))))
const custom = Buffer.concat([request.subarray(0,8), utf(key), request.subarray(-9)])
call(custom)
call(...job)
run()
const customSplit = sent.shift()
assert.equal(customSplit[3], 10)
assert(customSplit.includes('minecraft:plains'))
assert(customSplit.includes('minecraft:desert'))
writeFileSync('build/custom.bin',customSplit.subarray(12,-1))
assert.equal(sent.shift()[3], 8)
console.log('Updates across section boundaries and custom dimensions passed')

tick += 20n
world = 'minecraft:overworld'
call(request)
call(...job)
run()
assert.equal(sent.shift()[3], 10)
assert.equal(sent.shift()[3], 8)
const stripes = Buffer.alloc(2048)
for (let y = 1; y < 16; y += 2) stripes.fill(0x11, y * 128, (y + 1) * 128)
const striped = palette('block_states', 8, [utf('minecraft:stone'), utf('minecraft:air')], stripes)
data = tag(10, '', compound(tag(3, 'yPos', be(-4)), tag(9, 'sections', byte(10), be(24),
  ...Array.from({ length: 24 }, (_, i) => compound(tag(1, 'Y', byte((i-4)&255)), striped, biome)))))
call(explosion, 30n, 0)
run()
const parts = []
while (sent[0][3] === 10) {
  const part = sent.shift()
  assert.equal(part.at(-1), parts.length ? 0 : 1)
  assert.equal(part.readUInt32BE(8), part.length - 13)
  parts.push(part.subarray(12,-1))
}
assert(parts.length > 8)
assert.equal(sent.shift()[3], 9)
writeFileSync('build/large.bin', Buffer.concat(parts))
sent.length = 0
requestAt(1, 23)
call(...tasks.shift())
assert.equal(sent.length,4)
call(Buffer.from('0011000500000017','hex'))
call(...job)
assert.equal(tasks.length,0)
console.log('Large section transfer and mid-transfer cancellation passed')

// Two more large writes wrap the byte ring. The older section still has a subscriber.
call(explosion, 30n, 0)
run()
assert.equal(sent.filter(b => b[3] === 9).length, 2)
sent.length = 0
data = snapshot
call(event, 15n, 0)
run()
assert.equal(sent.shift()[3], 10)
assert.equal(sent.shift()[3], 9)
assert.equal(sent.length, 0)
console.log('Updates after cache eviction passed')

// DH fills both queues on reconnect. A zero timestamp still belongs to sync.
tick += 20n
settings = 'requests_per_second = 1\n'
requestAt(1, 31)
const syncAt = (id, timestamp) => {
  const b = Buffer.from(sync)
  b.writeUInt32BE(id, 4)
  b.writeBigUInt64BE(timestamp, b.length - 8)
  call(b)
  call(...job)
}
syncAt(32, 0n)
assert.equal(sent.length, 0)
assert.equal(tasks.length, 2)
tick += 20n
requestAt(2, 33)
syncAt(34, 1n)
assert.deepEqual(sent.splice(0).map(b => [b[3], b.readUInt32BE(4), b.readUInt32BE(8)]),
  [[6, 33, 0], [6, 34, 0]])
run()
assert.deepEqual(sent.filter(b => b[3] === 8).map(b => b.readUInt32BE(4)).sort((a, b) => a - b), [31, 32])
console.log('Independent generation and sync limits passed')

sent.length = 0
tickets.length = 0
wasm = instantiate()
assert.equal(wasm.calcite_v1_on_load(0n), 0)
settings = 'radius = 256\nslices_per_tick = 96\n'
call(config)
assert.equal(sent.shift().readUInt32BE(5), 256)
call(request)
call(...job)
pending = true
call(...tasks.shift())
assert.equal(tickets.length, 16)
pending = false
for (let i = 0; i < 4; i++) {
  const start = samples
  tick++
  call(...tasks.shift())
  assert.equal(samples - start, 4)
}
run()
assert.deepEqual(sent.shift(), split)
assert.equal(sent.shift()[3], 8)

tick += 20n
tickets.length = 0
pending = true
requestAt(1, 41)
requestAt(2, 42)
call(...tasks.shift())
call(...tasks.shift())
assert.equal(new Set(tickets.map(pair => pair.join(','))).size, 32)
pending = false
run()
assert.deepEqual(sent.filter(b => b[3] === 8).map(b => b.readUInt32BE(4)), [41, 42])
console.log('Batched snapshots, identical terrain and prefetch order passed')

sent.length = 0
tick += 20n
requestAt(64, 51)
requestAt(65, 52)
assert.equal(tasks.length, 1)
assert.equal(sent.length, 1)
assert.equal(sent[0][3], 6)
assert.equal(sent[0].readUInt32BE(4), 52)
assert.equal(sent[0].readUInt32BE(8), 1)
call(Buffer.from('001100010000','hex'))
call(...job)
assert.equal(tasks.length, 0)
console.log('256-chunk section edge limit passed')

let callback, result, writeCallback
const operations = []
const operation = Buffer.alloc(8)
operation.writeBigUInt64LE(55n)
let columnFiles = 0
host.async_file = (ctx, op, p, n, data, len, target, out) => {
  if (memory(p, n).toString() === 'baked/voxy/0000001fffffff06') {
    // An edit also deletes the columns prepared for Voxy.
    assert.equal(op, 3)
    columnFiles++
    return 0
  }
  assert.equal(memory(p, n).toString(), 'baked/0000001fffffff06')
  operations.push(op)
  if (op === 0) callback = BigInt(target)
  if (op === 1) {
    assert.deepEqual(memory(data, len), baked)
    writeCallback = BigInt(target)
  }
  operation.copy(memory(out, 8))
  return 0
}
host.async_result = (ctx, op, p, n) => {
  assert.equal(op, 55n)
  return result.copy(memory(p, n))
}
settings += 'baked_overworld = 1\n'
const baked = split.subarray(12, -1)
for (const mode of ['hit', 'old', 'missing', 'wrong position', 'bad length', 'bad frame', 'bad dates', 'edit', 'timeout', 'cancel']) {
  sent.length = 0
  wasm = instantiate()
  assert.equal(wasm.calcite_v1_on_load(0n), 0)
  const start = samples
  operations.length = 0
  callback = undefined
  call(request)
  call(...job)
  call(...tasks.shift())
  assert.notEqual(callback, undefined)
  result = Buffer.concat([byte(10), compound(tag(1, 'ok', byte(1)), tag(7, 'data', be(baked.length), baked))])
  if (mode === 'missing') result = Buffer.alloc(0)
  if (mode === 'bad frame') result[result.length - 21] = 4
  if (mode === 'bad length') result.writeUInt32BE(0xffffffff, 18 + 12)
  if (mode === 'wrong position') result[18] ^= 1
  if (mode === 'old') {
    result.writeBigUInt64BE(1n, result.length - 17)
    result.writeBigUInt64BE(1n, result.length - 9)
  }
  if (mode === 'bad dates') result.writeBigUInt64BE(1n, result.length - 9)
  if (mode === 'edit') call(event, 15n, 0)
  if (mode === 'cancel') {
    call(Buffer.from('0011000512345678','hex'))
    call(...job)
  }
  if (mode !== 'timeout') call(operation, callback, 6)
  run()
  if (mode === 'cancel') {
    assert.equal(sent.length, 0)
    continue
  }
  const hit = mode === 'hit' || mode === 'old'
  assert.equal(samples === start, hit, mode)
  assert.deepEqual(operations, hit ? [0] : mode === 'edit' ? [0, 3] : [0, 1])
  const expected = Buffer.from(split)
  if (mode === 'old') result.copy(expected, expected.length - 17, result.length - 17, result.length - 1)
  assert.deepEqual(sent.shift(), expected)
  assert.equal(sent.shift()[3], 8)
  if (mode === 'missing') {
    columnFiles = 0
    call(event, 15n, 0)
    call(operation, writeCallback, 6)
    assert.deepEqual(operations, [0, 1, 3, 3])
    assert.equal(columnFiles, 1)
    run()
  }
}
console.log('Persistent cache, live fallback, invalidation and cancellation passed')

// Build the same section through the Anvil reader and compare every byte except its two dates.
if (process.argv.includes('--bake')) {
  const dir = mkdtempSync('build/bake-')
  try {
    const file = dir + '/r.-1.0.mca'
    const region = Buffer.alloc(18 * 4096)
    for (let k = 0; k < 16; k++) {
      const x = -4 + (k >> 2), z = 4 + k % 4
      // Cover gzip and zlib, the two compression types that fit this small region file.
      const type = 1 + k % 2
      const chunk = (type === 1 ? gzipSync : deflateSync)(Buffer.concat([snapshot.subarray(0, -1),
        tag(3, 'xPos', be(x)), tag(3, 'zPos', be(z)), tag(8, 'status', utf('minecraft:full')), byte(0)]))
      assert(chunk.length + 5 <= 4096)
      region.writeUInt32BE((k + 2) * 256 + 1, (z * 32 + (x & 31)) * 4)
      Buffer.concat([be(chunk.length + 1), byte(type), chunk]).copy(region, (k + 2) * 4096)
    }
    writeFileSync(file, region.subarray(0, 17 * 4096))
    assert.equal(execFileSync('build/bake', [dir, file]).toString().trim(), '0 r.-1.0.mca')
    writeFileSync(file, region)
    assert.equal(execFileSync('build/bake', [dir, file]).toString().trim(), '1 r.-1.0.mca')
    assert(!existsSync(dir + '/voxy'))
    // The Voxy columns are extra files, written only where their folder exists.
    const both = dir + '/both'
    mkdirSync(both + '/voxy', {recursive: true})
    assert.equal(execFileSync('build/bake', [both, file]).toString().trim(), '1 r.-1.0.mca')
    writeFileSync('build/columns.bin', readFileSync(both + '/voxy/0000001fffffff06'))
    mkdirSync('build/region', {recursive: true})
    writeFileSync('build/region/r.-1.0.mca', region)
    const actual = readFileSync(dir + '/0000001fffffff06')
    assert.equal(actual.at(-20), 4)
    assert(actual.length < baked.length)
    let at = 12
    const raw = [actual.subarray(0, at)]
    for (let i = 0; i < 8; i++) {
      const n = actual.readUInt32BE(at)
      const bytes = zstdDecompressSync(actual.subarray(at + 4, at + 4 + n))
      raw.push(be(bytes.length), bytes)
      at += 4 + n
    }
    const trailer = Buffer.from(actual.subarray(at, -16))
    trailer[1] = 0
    assert.deepEqual(Buffer.concat([...raw, trailer]), baked.subarray(0, -16))
    writeFileSync('build/compressed.bin', actual)
    console.log('Anvil and live terrain match. Incomplete sections skipped.')
  } finally {
    rmSync(dir, {recursive: true})
  }
}

// A fresh server can acknowledge a current client directly from the persistent cache.
for (const packed of process.argv.includes('--bake') ? [false, true] : [false]) {
  const section = packed ? readFileSync('build/compressed.bin') : Buffer.from(baked)
  section.writeBigUInt64BE(1n, section.length - 16)
  section.writeBigUInt64BE(1n, section.length - 8)
  operations.length = sent.length = 0
  wasm = instantiate()
  assert.equal(wasm.calcite_v1_on_load(0n), 0)
  const before = samples
  syncAt(61, 1n)
  call(...tasks.shift())
  result = Buffer.concat([byte(10), compound(tag(1, 'ok', byte(1)), tag(7, 'data', be(section.length), section))])
  call(operation, callback, 6)
  run()
  assert.equal(sent.shift().toString('hex'), '001100080000003d00')
  syncAt(62, 0n)
  run()
  assert.deepEqual(sent.shift().subarray(12, -1), section)
  assert.equal(sent.shift()[3], 8)
  assert.equal(samples, before)
  assert.deepEqual(operations, [0])
}
console.log('Persistent sync skips current clients and sends older clients the cached section')

settings = 'baked_overworld = 1\nrequests_per_second = 64\nradius = 256\n'
wasm = instantiate()
assert.equal(wasm.calcite_v1_on_load(0n), 0)
sent.length = 0
call(config)
const limits = sent.shift()
assert.equal(limits.readUInt32BE(21), 64)
assert.equal(limits.readUInt32BE(31), 24)
assert.equal(limits.readUInt32BE(35), 4)
operations.length = 0
for (let id = 1; id <= 5; id++) {
  const b = Buffer.from(request)
  b.writeUInt32BE(id, 4)
  call(b)
  call(...job)
}
for (let i = 0; i < 5; i++) call(...tasks.shift())
assert.equal(operations.length, 4)
tick++
for (let i = 0; i < 5; i++) call(...tasks.shift())
assert.equal(operations.length, 5)
call(Buffer.from('001100010000','hex'))
call(...job)
assert.equal(tasks.length, 0)
console.log('Generation, sync and per-tick disk budgets passed')

// A burst spends both credits. Ten ticks later exactly one request fits again.
settings = 'requests_per_second = 2\n'
wasm = instantiate()
assert.equal(wasm.calcite_v1_on_load(0n), 0)
sent.length = 0
for (const id of [1, 2]) {
  requestAt(1, id)
  call(Buffer.concat([Buffer.from('00110005', 'hex'), be(id)]))
  call(...job)
}
tick += 9n
requestAt(1, 3)
assert.equal(sent.shift().readUInt32BE(8), 0)
tick++
requestAt(1, 4)
assert.equal(tasks.length, 1)
requestAt(2, 5)
assert.equal(sent.shift().readUInt32BE(8), 0)
assert.equal(sent.length, 0)
run()
assert.equal(sent.at(-1).readUInt32BE(4), 4)
console.log('Per-tick request refill passed')

const follow = () => call(Buffer.alloc(0), flight, 2)
// A dropped message never reaches the player queue. Accept exactly one copy.
settings = ''
wasm = instantiate()
assert.equal(wasm.calcite_v1_on_load(0n), 0)
sent.length = 0
call(request)
const original = job
job = undefined
tick += 8n
follow()
assert.equal(job, undefined)
tick++
follow()
assert.deepEqual(job, original)
call(...job)
run()
call(...original)
assert.equal(tasks.length, 0)
assert.deepEqual(sent.map(b => b[3]), [10, 8])
for (const cancel of ['0011000512345678', '001100010000']) {
  sent.length = 0
  call(request)
  const late = job
  call(Buffer.from(cancel, 'hex'))
  call(...job)
  job = undefined
  tick += 10n
  follow()
  assert.equal(job, undefined)
  call(...late)
  assert.equal(tasks.length, 0)
  assert.equal(sent.length, 0)
}
call(request)
tick += 601n
follow()
assert.deepEqual(sent.map(b => [b[3], b.readUInt32BE(4)]), [[6, 0x12345678]])
call(...job)
assert.equal(tasks.length, 0)
// A new request may reuse the same client ID while an old copy is in transit.
const expired = job
call(request)
call(...expired)
assert.equal(tasks.length, 0)
call(...job)
run()
assert.deepEqual(sent.splice(0).map(b => b[3]), [6, 10, 8])
for (let id = 1; id <= 81; id++) {
  const b = Buffer.from(request)
  b.writeUInt32BE(id, 4)
  call(b)
}
assert.deepEqual(sent.map(b => [b[3], b.readUInt32BE(4), b.readUInt32BE(8)]), [[6, 81, 0]])
call(Buffer.from('001100010000', 'hex'))
call(...job)
job = undefined
tick += 10n
follow()
assert.equal(job, undefined)
console.log('Lost messages recover once and respect cancellation, close and timeout')

let recoveredSurface
for (const mode of ['', 'anti_xray = 1\n']) {
  settings = mode
  scheduled = 0
  wasm = instantiate()
  assert.equal(wasm.calcite_v1_on_load(0n), 0)
  assert.equal(scheduled, 1)
  sent.length = 0
  call(request)
  call(...job)
  tick++
  call(...tasks.shift())
  const lost = tasks.shift()
  assert(lost)
  tick++
  follow()
  assert.equal(tasks.length, 0)
  tick++
  follow()
  assert.deepEqual(tasks, [lost])
  run()
  assert.equal(sent.length, 2)
  if (mode) recoveredSurface = sent[0]
  else assert.deepEqual(sent[0], split)
  assert.equal(sent.at(-1)[3], 8)
  tick += 12n
  follow()
  assert.equal(tasks.length, 0)
}
console.log('Interrupted live requests recover without flight prefetch, including anti-xray')

// A later job can observe the timeout before the lost callback is retried.
wasm = instantiate()
sent.length = 0
call(request)
call(...job)
tick++
call(...tasks.shift())
tasks.shift()
tick += 601n
const later = Buffer.from(request)
later.writeUInt32BE(42, 4)
call(later)
call(...job)
run()
assert.deepEqual(sent.map(b => [b[3], b.readUInt32BE(4)]), [[6, 0x12345678], [10, 42], [8, 42]])
console.log('Expired request received an error before the next section')

let playerX = -1, dimension = 1n, reports = 0
host.server_players = (ctx, p) => {
  const record = memory(p, 88).fill(0)
  record.writeBigUInt64LE(dimension, 8)
  record.writeDoubleLE(playerX, 32)
  record.writeDoubleLE(5.5, 48)
  return 88
}
host.async_file = (ctx, op, p, n, data, len, target, out) => {
  assert.equal(memory(p, n).toString(), op ? 'flight' : 'route')
  if (op) {
    reports++
    assert.equal(memory(data, len).readUInt32BE(8), 256)
    assert.equal(memory(data, len).readInt32BE(16), playerX)
    assert.equal(memory(data, len).readInt32BE(20), 5)
  } else assert.equal(BigInt(target), flight)
  operation.copy(memory(out, 8))
  return 0
}
settings = 'baked_overworld = 1\nflight_prefetch = 1\nradius = 256\n'
wasm = instantiate()
assert.equal(wasm.calcite_v1_on_load(0n), 0)
assert.equal(scheduled, 1)
tickets.length = 0
function route(stamp) {
  const words = [stamp, 0n, 0x5006n, 0xfffffff06n, 6n, 0x106n, 0x206n, 0x306n]
  const bytes = Buffer.alloc(words.length * 8)
  words.forEach((v, i) => bytes.writeBigUInt64BE(v, i * 8))
  result = Buffer.concat([byte(10), compound(tag(1, 'ok', byte(1)), tag(7, 'data', be(bytes.length), bytes))])
  call(operation, flight, 6)
}
follow()
route(1234560000n)
tick += 4n
follow()
assert.equal(tickets.length, 0)
route(1234567890n)
tick++
follow()
assert.equal(tickets.length, 64)
assert.deepEqual(tickets[0], [-64, 0])
playerX = 9000
tick++
follow()
assert.equal(tickets.length, 64)
console.log('Flight radius, timestamp, per-tick limit and teleport passed')

playerX = -1
requestAt(1, 7)
const dropped = tasks.shift()
assert(dropped)
tick += 10n
follow()
assert.deepEqual(tasks.shift(), dropped)
tick += 4n
follow()
assert.equal(tasks.length, 0)
dimension = 2n
tick += 4n
follow()
assert.equal(tickets.length, 64)
console.log('Lost player task rescheduled once')

// Skip a callback after a clean boundary. The completed chunk must survive.
const flightFiles = host.async_file
host.async_file = (ctx, op, p, n, ...rest) =>
  memory(p, n).toString().startsWith('baked/') ? -1 : flightFiles(ctx, op, p, n, ...rest)
dimension = 1n
tasks.length = sent.length = 0
wasm = instantiate()
assert.equal(wasm.calcite_v1_on_load(0n), 0)
call(request)
call(...job)
tick++
const firstSample = samples
call(...tasks.shift())
assert.equal(samples, firstSample + 1)
tasks.shift()
tick += 10n
follow()
run()
assert.equal(samples, firstSample + 16)
assert.deepEqual(sent.shift(), split)
console.log('Skipped callback preserved the completed chunk')

// An interruption inside the snapshot read must discard the unfinished sample.
settings = 'anti_xray = 1\n'
sent.length = 0
const scratch = host.scratch_read
const abort = new Error('test interruption')
let interrupt = false
host.scratch_read = (...args) => {
  if (interrupt) throw abort
  return scratch(...args)
}
wasm = instantiate()
host.scratch_read = scratch
assert.equal(wasm.calcite_v1_on_load(0n), 0)
call(request)
call(...job)
tick++
const beforeAbort = samples
call(...tasks.shift())
interrupt = true
// Enough cutoffs to exhaust the WASM stack if callbacks keep their abandoned frames.
const cutoffs = 100
for (let i = 0; i < cutoffs; i++) {
  tick++
  assert.throws(() => call(...tasks.shift()), abort)
  tick += 2n
  follow()
}
interrupt = false
run()
assert.equal(samples, beforeAbort + 1 + cutoffs + 16)
assert.deepEqual(sent[0], recoveredSurface)
assert.equal(sent.at(-1)[3], 8)
console.log('Interrupted snapshot restarted with a clean encoder')
settings = 'baked_overworld = 1\nflight_prefetch = 1\nradius = 256\n'

wasm = instantiate()
assert.equal(wasm.calcite_v1_on_load(0n), 0)
follow()
const beforeIdle = reports
const emptyRoute = Buffer.alloc(8)
emptyRoute.writeBigUInt64BE(1234567890n)
result = Buffer.concat([byte(10), compound(tag(1, 'ok', byte(1)), tag(7, 'data', be(8), emptyRoute))])
call(operation, flight, 6)
tick += 600n
follow()
assert.equal(reports, beforeIdle)
playerX += 64
tick += 4n
follow()
assert.equal(reports, beforeIdle + 1)
console.log('Idle planner sleeps and wakes on movement')
