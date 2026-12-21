import assert from 'node:assert/strict'
import { readFileSync, writeFileSync } from 'node:fs'

const channel = 'distant_horizons:msg'
const world = 'minecraft:overworld'
const current = 9n << 56n
const memory = (ptr, n) => Buffer.from(wasm.memory.buffer, ptr, n)
let input, job, pending = false, tick = 100n, samples = 0
const sent = []
const host = {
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
    memory(out, n).fill(0).writeBigUInt64LE(1n)
    return n
  },
  world_by_name(ctx, p, n, out) {
    assert.equal(memory(p, n).toString(), world)
    memory(out, 8).writeBigUInt64LE(1n)
  },
  server_now_millis(ctx, out) { memory(out, 8).writeBigUInt64LE(1234567890n) },
  server_tick(ctx, out) { memory(out, 8).writeBigUInt64LE(tick) },
  terrain_top_y(ctx, level, x, z, map, out) {
    samples++
    assert.equal(map, 1)
    assert(x >= -64 && x < 0 && z >= 64 && z < 128)
    memory(out, 4).writeInt32LE(z + x)
    return pending ? -18 : 0
  },
  terrain_block_get(ctx, level, pos, n, out) {
    const p = memory(pos, n)
    assert.equal(p.readInt32LE(4), p.readInt32LE() + p.readInt32LE(8) - 1)
    memory(out, 4).writeInt32LE(p.readInt32LE() < -32 ? 3 : 4)
  },
  block_state_name(ctx, state, p, n) {
    return memory(p, n).write(state === 3 ? 'minecraft:stone' : 'minecraft:grass_block[snowy=false]')
  }
}
const { instance: { exports: wasm } } = await WebAssembly.instantiate(
  readFileSync('build/ridgeline.wasm'), { calcite_v1: host })
assert.equal(wasm.calcite_v1_on_load(0n), 0)
function call(data, target = 0n) {
  input = data
  assert.equal(wasm.calcite_v1_on_call(target ? 2n : 1n, 3, target, data.length), 0)
}
const config = Buffer.alloc(43)
config.writeUInt32BE(0x110004)
call(config)
assert.equal(sent[0].length, 43)
assert.equal(sent[0][4], 1)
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
assert.equal(samples, 256)
const split = sent.shift()
assert.equal(split.readUInt32BE(), 0x11000a)
assert.equal(split.readUInt32BE(8), split.length - 13)
assert.equal(split.at(-1), 1)
assert.equal(split.readUInt32BE(4), 0x12345678)
assert(split.includes('minecraft:plains_DH-BSW_minecraft:stone'))
assert.equal(sent[0].toString('hex'), '0011000812345678011234567800000000')
writeFileSync('build/split.bin', split)
writeFileSync('build/response.bin', sent.shift())
call(...job)
assert.equal(samples, 256)
assert.equal(sent.shift().toString('hex'), '001100081234567800')
tick++
pending = true
call(...job)
assert.equal(samples, 257)
assert.equal(sent.shift().toString('hex'), '001100081234567800')
console.log('WASM handshake, section delivery, malformed input, tick limit and missing terrain passed')
