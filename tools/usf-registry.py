#!/usr/bin/env python3
"""The registry of the Pixel 9 Pro's (caiman) sensor hub, made from the phone's own vendor scripts.

  tools/usf-registry.py OUT SCRIPT...

Google's sensor hub (USF, in the AoC) lists no physical sensor until it has been given the registry: text scripts of
/vendor/etc/sensors/registry, sent as requests of type 24 to object 5. drivers/board/zuma_aoc.c (usf=1 or more) sends what
this writes, from /private/var/hakios/fw/usf-registry.bin on the phone. For caiman, in this order: caiman_common.reg,
caiman_dvt.reg, motion_state.reg, power.reg, and a last one of two lines, "+/" and "  loaded=1". The scripts are Google's:
neither they nor the file made from them belong in this repository.

OUT: "HKUR0001", then for each message its length (u16), whether an answer follows it (u16), and the message.
"""
import re
import struct
import sys
from pathlib import Path

CDT = 0x96100           # the board's id in the hub's terms (the scripts' blocks are filtered by it)
WHOLE_MAX = 960         # a longer message goes as fragments ...
FRAGMENT = 940          # ... of this much each
DRIVER = Path(__file__).resolve().parents[1] / 'drivers/board/zuma_aoc.c'
OUTER = bytes.fromhex('0c00000008000c000400080008000000')


def words(*values):
    return struct.pack('<%dI' % len(values), *values)


def padded(data):
    return data + b'\0' * (-len(data) % 4)


def template():
    """the driver's own request (usf_t_lookup), whose envelope is the same"""
    found = re.search(r'usf_t_lookup\[\] = \{([^}]*)\}', DRIVER.read_text())
    data = bytes(int(x, 16) for x in found.group(1).split(','))
    assert data[:16] == OUTER and struct.unpack_from('<I', data, 64)[0] == 40
    return data


def request(envelope, destination, kind, transaction, payload):
    head = bytearray(envelope[:68])
    struct.pack_into('<3I', head, 48, destination, kind, transaction)
    struct.pack_into('<I', head, 64, len(payload))
    body = padded(bytes(head[28:68]) + payload)
    struct.pack_into('<I', head, 24, len(body))
    return bytes(head[:28]) + body


def script(text):
    """a table of the script, its end's 0 included, and the board's id"""
    data = text.encode() + b'\0'
    return words(12) + struct.pack('<4H', 8, 12, 4, 8) + words(8, 8, CDT) + words(len(data)) + padded(data)


def fragment(total, offset, data):
    body = (words(16) + struct.pack('<6H', 12, 20, 4, 8, 12, 16) + words(12, 1, total, offset, 4, len(data)) + padded(data))
    return OUTER + words(3, 4, len(body)) + body


def main():
    if len(sys.argv) < 3:
        sys.exit(__doc__)
    envelope, out, count = template(), b'HKUR0001', 0
    for number, name in enumerate(sys.argv[2:], 1):
        text = Path(name).read_text(encoding='utf-8', errors='replace')
        message = request(envelope, 5, 24, 0x4000 + number, script(text))
        if len(message) <= WHOLE_MAX:
            pieces = [message]
        else:
            pieces = [fragment(len(message), o, message[o:o + FRAGMENT]) for o in range(0, len(message), FRAGMENT)]
        for i, piece in enumerate(pieces):
            out += struct.pack('<HH', len(piece), int(i == len(pieces) - 1)) + piece
        count += len(pieces)
    Path(sys.argv[1]).write_bytes(out)
    print(f'{count} messages, {len(out)} bytes')


if __name__ == '__main__':
    main()
