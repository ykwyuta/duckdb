# Generates the hand-made bcp test files in this directory: layouts that are hard to produce with bcp itself.
# The other files are exported from SQL Server - see README.md.
import os
import struct

HERE = os.path.dirname(os.path.abspath(__file__))


def int32(v):
    return struct.pack('<i', v)


def prefix2(b):
    return struct.pack('<H', len(b)) + b


def prefix8(b):
    return struct.pack('<Q', len(b)) + b


def utf16(s):
    return s.encode('utf-16-le')


def write(name, data):
    with open(os.path.join(HERE, name), 'wb') as f:
        f.write(data)


# latin1.dat: native format of (id int NOT NULL, name varchar) in code page 1252 / latin-1
latin1 = b''
for id, name in [(1, 'café'), (2, 'naïve'), (3, 'plain')]:
    latin1 += int32(id) + prefix2(name.encode('latin-1'))
write('latin1.dat', latin1)

# chunked.dat: (id int NOT NULL, value nvarchar(max)) - a value of unknown length is stored as chunks
chunked = int32(1) + struct.pack('<Q', 0xFFFFFFFFFFFFFFFE)
for part in ['Hello, ', 'chunked ', 'world']:
    chunked += struct.pack('<I', len(utf16(part))) + utf16(part)
chunked += struct.pack('<I', 0)
chunked += int32(2) + prefix8(utf16('not chunked'))
chunked += int32(3) + b'\xff' * 8
write('chunked.dat', chunked)
