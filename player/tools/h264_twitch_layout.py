#!/usr/bin/env python3
"""Rewrite an H.264 MPEG-TS with two layouts seen in live Twitch streams.

usage: h264_twitch_layout.py INPUT.ts OUTPUT.ts

1. The last bytes of some pictures move to the front of the next PES, so PES
   and picture boundaries differ. Tail lengths vary, so start codes also fall
   across TS packets.
2. Each keyframe gets one SEI NAL holding a buffering period and a picture
   timing message, which libavc's SEI parser misreads.

The encoded pictures are unchanged: decoded output must match the input's.
"""
import sys

SIZE = 188
SEI = bytes.fromhex("00000106000780f1c6006dd8c0" "010700007800000404" "80")


def payload_offset(packet):
    return 4 + (1 + packet[4] if packet[3] & 0x20 else 0)


def packetize(pid, counter, pes):
    out = bytearray()
    first = True
    while pes:
        head = bytearray([0x47, (0x40 if first else 0) | pid >> 8, pid & 255, 0x10 | counter])
        room = SIZE - 4
        if len(pes) < room:
            stuffing = room - len(pes)
            head[3] |= 0x20
            head.append(stuffing - 1)
            if stuffing > 1:
                head += b"\0" + b"\xff" * (stuffing - 2)
            room = len(pes)
        out += head + pes[:room]
        pes = pes[room:]
        counter = (counter + 1) & 15
        first = False
    return out, counter


def main():
    data = open(sys.argv[1], "rb").read()
    packets = [data[i:i + SIZE] for i in range(0, len(data), SIZE)]
    video = None
    items = []                  # other packets, or [PES header, picture]
    for packet in packets:
        pid = (packet[1] & 31) << 8 | packet[2]
        body = packet[payload_offset(packet):] if packet[3] & 0x10 else b""
        if video is None and packet[1] & 0x40 and body[:4] == b"\0\0\1\xe0":
            video = pid
        if pid != video:
            items.append(packet)
        elif packet[1] & 0x40:
            size = 9 + body[8]
            header = body[:4] + b"\0\0" + body[6:size]
            current = [header, bytearray(body[size:])]
            items.append(current)
        else:
            current[1] += body
    pictures = [item for item in items if isinstance(item, list)]
    for _, picture in pictures:
        keyframe = picture.find(b"\0\0\1\x65")
        if keyframe >= 0:
            picture[keyframe:keyframe] = SEI
    for index in range(len(pictures) - 2, -1, -1):
        picture = pictures[index][1]
        # 1-400 bytes; every third picture keeps its own PES.
        tail = min(1 + index * 37 % 400, len(picture) - 8) if index % 3 else 0
        if tail > 0:
            pictures[index + 1][1][:0] = picture[-tail:]
            del picture[-tail:]
    counter = 0
    with open(sys.argv[2], "wb") as output:
        for item in items:
            if isinstance(item, list):
                item, counter = packetize(video, counter, bytes(item[0] + item[1]))
            output.write(item)


if __name__ == "__main__":
    main()
