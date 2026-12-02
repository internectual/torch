#!/usr/bin/env python3
"""Finish a synthetic 25034 Torch observer replay.

This is for the offline capture prototype, not a normal Tribes 2 recording.
It preserves the opening snapshot and server playback data. In a live Torch
observer session no native Move packets are sent, so the server's move ACK
remains zero. In a .rec the retail client generates pending moves from the
recorded ticks and stalls once the queue fills unless those moves are retired.
"""
import argparse
import math
from pathlib import Path
import struct
import zlib

MAGIC = b"\x11Tribes2 Recording\x04\x00\x33\x00"
PACKET, MOVE, INFO = 0, 2, 3
MAX_TRACK_BYTES = 128 * 1024 * 1024
KEEPALIVE_TICKS = 12


def _ack_field(packet):
    data = int.from_bytes(packet, "little")
    ack_bytes = (data >> 22) & 7
    if len(packet) < 4 or not data & 1 or (data >> 20) & 3 or ack_bytes > 4:
        raise ValueError("expected a server data packet in an observer track")
    at = 25 + 8 * ack_bytes
    for _ in range(2):  # current and maximum rate settings
        at += 1 + (20 if data & (1 << at) else 0)
    if at + 32 > len(packet) * 8:
        raise ValueError("truncated GameConnection state")
    return data, at


def _block(kind, payload):
    return struct.pack("<H", (kind << 12) | len(payload)) + payload


def finish_observer_rec(file, fov=90.0, first_person=True):
    if len(file) < 30 or not file.startswith(MAGIC):
        raise ValueError("expected a 25034 recording")
    if not math.isfinite(fov) or not 1 <= fov <= 179:
        raise ValueError("invalid observer field of view")
    duration, seed_size = struct.unpack_from("<II", file, len(MAGIC))
    end_seed = 30 + seed_size
    if not seed_size or end_seed >= len(file):
        raise ValueError("missing opening snapshot or playback timeline")
    inflater = zlib.decompressobj(-zlib.MAX_WBITS)
    track = inflater.decompress(file[end_seed:], MAX_TRACK_BYTES + 1)
    if len(track) > MAX_TRACK_BYTES or not inflater.eof or inflater.unused_data:
        raise ValueError("incomplete or oversized playback timeline")
    result = bytearray()
    tick = pos = packets = sequence = last_packet_tick = 0
    parity = None
    info = _block(INFO, struct.pack("<B3xf", first_person, fov))

    def emit_packet(data, at, size):
        nonlocal sequence, last_packet_tick
        sequence += 1
        data = (data & ~(511 << 2)) | ((sequence & 511) << 2)
        data |= max(0, tick - 1) << at
        result.extend(_block(PACKET, data.to_bytes(size, "little")))
        result.extend(info)
        last_packet_tick = tick

    while pos < len(track):
        if len(track) - pos < 2:
            raise ValueError("truncated playback block")
        header, = struct.unpack_from("<H", track, pos)
        kind, size = header >> 12, header & 0xfff
        start = pos + 2
        pos = start + size
        if pos > len(track):
            raise ValueError("truncated playback payload")
        payload = track[start:pos]
        if kind == MOVE and size == 64 and not any(payload):
            # A neutral packed axis is 16 (maps to raw float 0.0).
            result += _block(MOVE, struct.pack("<III", 16, 16, 16) + bytes(52))
            tick += 1
            if tick - last_packet_tick >= KEEPALIVE_TICKS:
                if parity is None:
                    raise ValueError("long gap before the first server packet")
                # A data packet with no rates, GameConnection changes,
                # NetEvents or ghosts, just a cumulative replay Move ACK.
                # 25 header + 2 rate flags + 32 ACK + 8 game flags +
                # 2 event terminators + 1 ghost flag = 70 bits (9 bytes).
                emit_packet(1 | parity, 27, 9)
        elif kind == PACKET:
            data, at = _ack_field(payload)
            if parity is None:
                parity = data & 2
            captured_sequence = (data >> 2) & 511
            if ((data >> at) & 0xffffffff or (data & 2) != parity or
                    captured_sequence != ((packets + 1) & 511)):
                raise ValueError("track does not use the observer prototype's transport")
            # Only acknowledge replay ticks strictly behind this packet. The
            # stock engine reads a boundary ahead of consuming the queued Move.
            emit_packet(data, at, size)
            packets += 1
        else:
            raise ValueError("not a packet/neutral-tick Torch observer capture")
        if len(result) > MAX_TRACK_BYTES:
            raise ValueError("finished playback timeline exceeds the size limit")
    if not packets or not tick or duration != tick * 32:
        raise ValueError("playback timeline does not match its duration")
    compressor = zlib.compressobj(wbits=-zlib.MAX_WBITS)
    return file[:end_seed] + compressor.compress(result) + compressor.flush()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("source", type=Path)
    parser.add_argument("destination", type=Path)
    parser.add_argument("--fov", type=float, default=90)
    parser.add_argument("--third-person", action="store_true")
    args = parser.parse_args()
    try:
        if args.source.resolve() == args.destination.resolve():
            raise ValueError("choose a separate destination")
        if args.source.stat().st_size > MAX_TRACK_BYTES:
            raise ValueError("input exceeds the size limit")
        finished = finish_observer_rec(args.source.read_bytes(), args.fov, not args.third_person)
        with args.destination.open("xb") as output:
            output.write(finished)
    except (OSError, ValueError, zlib.error) as exc:
        parser.exit(1, f"observer recording: {exc}\n")


if __name__ == "__main__":
    main()
