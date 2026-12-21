import assert from 'node:assert/strict'
import { readFileSync, writeFileSync } from 'node:fs'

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

const host = {
  log() {},
  channel_register(ctx, p, n, mask) {
    assert.equal(memory(p, n).toString(), channel)
    assert.equal(mask, 16)
    return 0
  },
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
    assert.equal(memory(p, n).toString(), world)
    memory(out, 8).writeBigUInt64LE(worldId())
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
    assert.equal(player, 7n)
    tasks.push([Buffer.from(memory(p, n)), BigInt(id), 2])
    memory(out, 8).writeBigUInt64LE(11n)
  },
  task_cancel() { tasks.length = 0 }
}
const { instance: { exports: wasm } } = await WebAssembly.instantiate(
  readFileSync('build/ridgeline.wasm'), { calcite_v1: host })
assert.equal(wasm.calcite_v1_on_load(0n), 0)
function call(data, target = 0n, kind = 3) {
  input = data
  assert.equal(wasm.calcite_v1_on_call(target ? 2n : 1n, kind, target, data.length), 0)
}
const config = Buffer.alloc(43)
config.writeUInt32BE(0x110004)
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
