// Arrow C Data buffers cross the worker boundary by transfer, never as Wasm pointers.
const utf8 = new TextDecoder('utf-8', { fatal: true, ignoreBOM: true });
const bit = (bytes, i) => (bytes[i >> 3] & (1 << (i & 7))) !== 0;

function decimal(data, row, field) {
    const words = new DataView(data.buffer, data.byteOffset + row * 16, 16);
    const value = (words.getBigInt64(8, true) << 64n) + words.getBigUint64(0, true);
    if (field.type === 'HUGEINT') return value;
    const scale = Number(field.format.split(',')[1]);
    if (!scale) return String(value);
    const digits = String(value < 0n ? -value : value).padStart(scale + 1, '0');
    return (value < 0n ? '-' : '') + digits.slice(0, -scale) + '.' + digits.slice(-scale);
}

export function *rows(batch) {
    const readers = batch.columns.map(({ validity, data, offsets }, j) => {
        const field = batch.fields[j];
        const read = offsets ? i => utf8.decode(data.subarray(offsets[i], offsets[i + 1]))
            : field.format === 'b' ? i => bit(data, i)
            : field.format.startsWith('d:') ? i => decimal(data, i, field)
            : i => data[i];
        return i => bit(validity, i) ? read(i) : null;
    });
    for (let i = 0; i < batch.length; i++) yield readers.map(read => read(i));
}

// Optional Apache Arrow JS adapter. The caller supplies the library, so the
// core browser package can also be used offline without an npm dependency.
export function toArrow(batch, arrow) {
    const children = batch.columns.map(({ data, offsets, validity, nullCount }, j) => {
        const { format } = batch.fields[j];
        const names = { l: 'Int64', i: 'Int32', s: 'Int16', b: 'Bool', u: 'Utf8',
            f: 'Float32', g: 'Float64', tdD: 'DateDay', ttu: 'TimeMicrosecond',
            'tsu:': 'TimestampMicrosecond', 'tsu:UTC': 'TimestampMicrosecond', 'tsn:': 'TimestampNanosecond' };
        let type;
        if (format.startsWith('d:')) {
            const [precision, scale] = format.slice(2).split(',').map(Number);
            type = new arrow.Decimal(scale, precision, 128);
        } else {
            type = new arrow[names[format]](format === 'tsu:UTC' ? 'UTC' : undefined);
        }
        return arrow.makeData({ type, length: batch.length, nullCount, nullBitmap: validity,
            data, valueOffsets: offsets });
    });
    const fields = batch.fields.map((field, j) => new arrow.Field(field.name, children[j].type, true));
    const root = arrow.makeData({ type: new arrow.Struct(fields), length: batch.length, children });
    return new arrow.RecordBatch(new arrow.Schema(fields), root);
}
