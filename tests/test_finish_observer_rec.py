"""Tests for Torch's offline spectator .rec export prototype."""
import struct
import unittest
import zlib

from tools.finish_observer_rec import MAGIC, _ack_field, _block, finish_observer_rec


def packet(sequence, rate_flags=(False, False), ack_bytes=0, move_ack=0):
    word = 1 | ((sequence & 511) << 2) | (ack_bytes << 22)
    offset = 25 + 8 * ack_bytes
    for rate in rate_flags:
        if rate:
            word |= (1 | (0x53987 << 1)) << offset
        offset += 21 if rate else 1
    word |= move_ack << offset
    word |= 0x3b4321 << (offset + 32)
    return word.to_bytes((offset + 32 + 24 + 7) // 8, "little")


def recording(timeline, ticks):
    c = zlib.compressobj(wbits=-15)
    return MAGIC + struct.pack("<II", ticks * 32, 4) + b"seed" + c.compress(timeline) + c.flush()


def blocks(result):
    raw = zlib.decompress(result[34:], wbits=-15)
    pos = 0
    while pos < len(raw):
        header, = struct.unpack_from("<H", raw, pos)
        start = pos + 2
        pos = start + (header & 0xfff)
        yield header >> 12, raw[start:pos]


class FinishObserverRecording(unittest.TestCase):
    def test_only_reconciles_observer_ack_and_writes_neutral_ticks(self):
        move = _block(2, bytes(64))
        packets = [packet(1), packet(2, (True, False), 4), packet(3, (False, True), 1)]
        source = recording(_block(0, packets[0]) + move * 2 + _block(0, packets[1])
                           + move * 9 + _block(0, packets[2]), 11)
        result = finish_observer_rec(source, 97, first_person=False)
        self.assertEqual(result[:34], source[:34])
        emitted = list(blocks(result))
        self.assertEqual([data for kind, data in emitted if kind == 3], [struct.pack("<B3xf", 0, 97)] * 3)
        self.assertEqual([data for kind, data in emitted if kind == 2],
                         [struct.pack("<III", 16, 16, 16) + bytes(52)] * 11)
        for original, updated, ack in zip(packets, (p for k, p in emitted if k == 0), (0, 1, 10), strict=True):
            word, at = _ack_field(original)
            self.assertEqual(int.from_bytes(updated, "little"), word | (ack << at))

    def test_gap_keeps_the_stock_move_queue_drained(self):
        # The real failed capture had a 101-tick loading gap. Preserve its
        # duration while keeping the input ACK more recent than the queue cap.
        first, second = packet(1), packet(2)
        source = recording(_block(0, first) + _block(2, bytes(64)) * 101 + _block(0, second), 101)
        tick = 0
        acks = []
        for kind, payload in blocks(finish_observer_rec(source)):
            if kind == 2:
                tick += 1
            if kind == 0:
                word, at = _ack_field(payload)
                acks.append((tick, (word >> 2) & 511, (word >> at) & 0xffffffff))
                if tick not in (0, 101):
                    self.assertEqual(len(payload), 9)
                    self.assertEqual(word >> (at + 32), 0)
        targets = [0, *range(12, 101, 12), 101]
        self.assertEqual(acks, [(t, i, max(0, t - 1)) for i, t in enumerate(targets, 1)])

    def test_refuses_native_moves_and_other_timeline_blocks(self):
        for invalid in (_block(0, packet(1, move_ack=3)), _block(1, b""), _block(2, b"A" * 64)):
            with self.subTest(invalid=invalid):
                with self.assertRaises(ValueError):
                    finish_observer_rec(recording(invalid + _block(2, bytes(64)), 1))

    def test_refuses_truncated_tracks_and_mismatched_duration(self):
        valid_blocks = _block(2, bytes(64)) + _block(0, packet(1))
        for invalid in (recording(valid_blocks, 1)[:-1], recording(valid_blocks, 12),
                        recording(valid_blocks[:-1], 1)):
            with self.assertRaises(ValueError):
                finish_observer_rec(invalid)


if __name__ == "__main__":
    unittest.main()
