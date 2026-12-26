// NBT writers shared by the tests.
export const be = (value, n = 4) => {
  const b = Buffer.alloc(n)
  b.writeUIntBE(value >>> 0, 0, n)
  return b
}
export const byte = value => be(value, 1)
export const utf = s => Buffer.concat([be(s.length, 2), Buffer.from(s)])
export const tag = (type, key, ...values) => Buffer.concat([byte(type), utf(key), ...values])
export const compound = (...values) => Buffer.concat([...values, byte(0)])
export const palette = (name, type, names, data) => tag(10, name, compound(
  tag(9, 'palette', byte(type), be(names.length), ...names),
  ...(data ? [tag(12, 'data', be(data.length / 8), data)] : [])))
