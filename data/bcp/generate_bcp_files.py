# Generates the SQL Server bcp test files in this directory.
# The files follow the layout bcp uses for native (-n), unicode native (-N) and character (-c) format.
import datetime
import decimal
import os
import struct
import uuid

HERE = os.path.dirname(os.path.abspath(__file__))


def prefix1(b):
    return bytes([len(b)]) + b


def prefix2(b):
    return struct.pack('<H', len(b)) + b


def prefix8(b):
    return struct.pack('<Q', len(b)) + b


NULL1 = b'\xff'
NULL2 = b'\xff\xff'
NULL8 = b'\xff' * 8


def int32(v):
    return struct.pack('<i', v)


def int64(v):
    return struct.pack('<q', v)


def int16(v):
    return struct.pack('<h', v)


def float32(v):
    return struct.pack('<f', v)


def float64(v):
    return struct.pack('<d', v)


def dec(v, p, s):
    d = decimal.Decimal(v)
    mag = int(abs(d) * (10**s))
    return bytes([p, s, 1 if d >= 0 else 0]) + mag.to_bytes(16, 'little')


def money(v):
    u = int(decimal.Decimal(v) * 10000) & 0xFFFFFFFFFFFFFFFF
    return struct.pack('<II', u >> 32, u & 0xFFFFFFFF)


def smallmoney(v):
    return int32(int(decimal.Decimal(v) * 10000))


def sql_datetime(dt):
    delta = dt - datetime.datetime(1900, 1, 1)
    ticks = round((delta.seconds + delta.microseconds / 1e6) * 300)
    return struct.pack('<iI', delta.days, ticks)


def smalldatetime(dt):
    delta = dt - datetime.datetime(1900, 1, 1)
    return struct.pack('<HH', delta.days, delta.seconds // 60)


def date(d):
    return (d - datetime.date(1, 1, 1)).days.to_bytes(3, 'little')


def time(t, scale):
    micros = ((t.hour * 60 + t.minute) * 60 + t.second) * 10**6 + t.microsecond
    ticks = micros * 10**scale // 10**6
    return ticks.to_bytes(3 if scale <= 2 else 4 if scale <= 4 else 5, 'little')


def datetime2(dt, scale):
    return time(dt.time(), scale) + date(dt.date())


def datetimeoffset(dt_utc, offset_minutes, scale):
    return time(dt_utc.time(), scale) + date(dt_utc.date()) + int16(offset_minutes)


def guid(s):
    return uuid.UUID(s).bytes_le


def utf16(s):
    return s.encode('utf-16-le')


def write(name, data):
    with open(os.path.join(HERE, name), 'wb') as f:
        f.write(data)


# all_types.dat: native format (-n) of a table whose columns are all nullable
def all_types_row(values):
    (id, b, ti, si, bi, r, f, d, m, sm, dt, sdt, dd, t, dt2, dto, g, vc, nvc, vb, vmax, nmax) = values
    out = b''
    out += prefix1(int32(id)) if id is not None else NULL1
    out += prefix1(bytes([b])) if b is not None else NULL1
    out += prefix1(bytes([ti])) if ti is not None else NULL1
    out += prefix1(int16(si)) if si is not None else NULL1
    out += prefix1(int64(bi)) if bi is not None else NULL1
    out += prefix1(float32(r)) if r is not None else NULL1
    out += prefix1(float64(f)) if f is not None else NULL1
    out += prefix1(dec(d, 10, 2)) if d is not None else NULL1
    out += prefix1(money(m)) if m is not None else NULL1
    out += prefix1(smallmoney(sm)) if sm is not None else NULL1
    out += prefix1(sql_datetime(dt)) if dt is not None else NULL1
    out += prefix1(smalldatetime(sdt)) if sdt is not None else NULL1
    out += prefix1(date(dd)) if dd is not None else NULL1
    out += prefix1(time(t, 7)) if t is not None else NULL1
    out += prefix1(datetime2(dt2, 3)) if dt2 is not None else NULL1
    out += prefix1(datetimeoffset(dto[0], dto[1], 7)) if dto is not None else NULL1
    out += prefix1(guid(g)) if g is not None else NULL1
    out += prefix2(vc.encode('utf-8')) if vc is not None else NULL2
    out += prefix2(utf16(nvc)) if nvc is not None else NULL2
    out += prefix2(vb) if vb is not None else NULL2
    out += prefix8(vmax.encode('utf-8')) if vmax is not None else NULL8
    out += prefix8(utf16(nmax)) if nmax is not None else NULL8
    return out


rows = [
    (
        1,
        1,
        200,
        -12345,
        9007199254740993,
        1.5,
        3.25,
        '12345678.91',
        '922337203685477.5807',
        '-214748.3648',
        datetime.datetime(2024, 1, 15, 10, 30, 0, 500000),
        datetime.datetime(2024, 2, 29, 23, 59),
        datetime.date(2024, 12, 31),
        datetime.time(13, 45, 30, 123456),
        datetime.datetime(2001, 2, 3, 4, 5, 6, 789000),
        (datetime.datetime(2024, 6, 1, 3, 0, 0), 540),
        '6F9619FF-8B86-D011-B42D-00C04FC964FF',
        'hello',
        'こんにちは',
        b'\xde\xad\xbe\xef',
        'a long value',
        '日本語テキスト 😀',
    ),
    tuple([2] + [None] * 21),
    (
        3,
        0,
        0,
        32767,
        -9223372036854775808,
        -0.25,
        -1e100,
        '-0.05',
        '-1',
        '0.0001',
        datetime.datetime(1753, 1, 1),
        datetime.datetime(1900, 1, 1),
        datetime.date(1, 1, 1),
        datetime.time(0, 0),
        datetime.datetime(9999, 12, 31, 23, 59, 59, 999000),
        (datetime.datetime(2000, 1, 1, 12, 0, 0), -300),
        '00000000-0000-0000-0000-000000000000',
        '',
        '',
        b'',
        '',
        '',
    ),
]
write('all_types.dat', b''.join(all_types_row(r) for r in rows))

# not_null.dat: native format of NOT NULL columns, which have no length prefix
not_null = b''
for id, name, amount, ts in [
    (1, 'a', '1.5', datetime.datetime(1900, 1, 1)),
    (2, 'bb', '-2.5', datetime.datetime(1753, 1, 1, 12, 0)),
    (3, 'ccc', '9999.9', datetime.datetime(2020, 5, 17, 8, 15, 30)),
]:
    not_null += int32(id) + prefix2(name.encode()) + prefix1(dec(amount, 5, 1)) + sql_datetime(ts)
write('not_null.dat', not_null)

# unicode_native.dat: unicode native format (-N) - varchar columns are stored as unicode
unicode_native = b''
for id, name in [(1, 'Zürich'), (2, None), (3, '東京')]:
    unicode_native += prefix1(int32(id)) + (prefix2(utf16(name)) if name is not None else NULL2)
write('unicode_native.dat', unicode_native)

# latin1.dat: native format of a varchar column in code page 1252 / latin-1
latin1 = b''
for id, name in [(1, 'café'), (2, 'naïve'), (3, 'plain')]:
    latin1 += int32(id) + prefix2(name.encode('latin-1'))
write('latin1.dat', latin1)

# chunked.dat: an nvarchar(max) value of unknown length, stored as chunks
chunked = int32(1) + struct.pack('<Q', 0xFFFFFFFFFFFFFFFE)
for part in ['Hello, ', 'chunked ', 'world']:
    chunked += struct.pack('<I', len(utf16(part))) + utf16(part)
chunked += struct.pack('<I', 0)
chunked += int32(2) + prefix8(utf16('not chunked'))
chunked += int32(3) + NULL8
write('chunked.dat', chunked)

# character.dat: character format (-c), tab separated with CRLF line endings
write(
    'character.dat',
    b'1\tAlice\t2024-01-15 10:30:00.000\t12.50\r\n'
    + b'2\t\t\t\r\n'
    + b'3\t\x00\t1999-12-31 23:59:59.997\t-0.75\r\n',
)

# skip.dat: native format of three NOT NULL int columns - the format files skip or reorder them
write('skip.dat', b''.join(int32(a) + int32(b) + int32(c) for a, b, c in [(1, 10, 100), (2, 20, 200)]))

# truncated.dat: the last row of not_null.dat is cut off
write('truncated.dat', not_null[:-5])
