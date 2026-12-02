#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""smolrfb_audioclient.py - a VNC viewer that only listens.

    smolrfb_audioclient.py <port> --seconds S [--wav OUT.wav] [--log OUT.json]
        [--rate 48000] [--channels 2] [--format 3]
        [--no-audio | --offer-only] [--raw OUT.bin] [--keys N]

Speaks enough RFB 3.8 to be a viewer -- it asks for framebuffer updates
and parses them, as a real one would, so audio shares the socket with
pictures -- and QEMU's audio extension the way gtk-vnc does: list
pseudo-encoding -259, wait for the server's empty -259 rectangle, then
set the format and enable. Data goes to a WAV (as S16 whatever was asked
for, so it can be listened to) and the arrival time of every data message
to the log, which is what the latency and jitter figures come from.

--no-audio never lists -259 and --offer-only lists it but never enables;
either way any audio message from the server is a failure. --raw keeps
every byte after ServerInit for comparison, and --keys presses a key per
update so that a server can answer with something deterministic.

Standard library only.
"""

import argparse
import json
import select
import socket
import struct
import sys
import time
import wave

ENC_RAW = 0
ENC_QEMU_AUDIO = -259
FMT_BYTES = {0: 1, 1: 1, 2: 2, 3: 2, 4: 4, 5: 4}


def fail(why):
    print("FAIL:", why)
    sys.exit(1)


class Conn:
    def __init__(self, port):
        self.s = socket.create_connection(("127.0.0.1", port), timeout=10)
        self.s.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        self.buf = bytearray()
        self.raw = bytearray()
        self.keep_raw = False

    def fill(self, timeout):
        r, _, _ = select.select([self.s], [], [], timeout)
        if not r:
            return False
        d = self.s.recv(1 << 20)
        if not d:
            fail("server closed the connection")
        self.buf += d
        if self.keep_raw:
            self.raw += d
        return True

    def need(self, n):
        t_end = time.monotonic() + 10
        while len(self.buf) < n:
            if time.monotonic() > t_end:
                fail("timed out waiting for %d bytes" % n)
            self.fill(1.0)
        b = bytes(self.buf[:n])
        del self.buf[:n]
        return b

    def send(self, b):
        self.s.sendall(b)


def to_s16(data, fmt, ch):
    """Client-format bytes -> list of (l, r) S16 frames."""
    nb = FMT_BYTES[fmt]
    out = []
    step = nb * ch
    for i in range(0, len(data) - step + 1, step):
        v = []
        for c in range(ch):
            b = data[i + c * nb:i + (c + 1) * nb]
            if fmt == 0:
                x = (b[0] - 128) << 8
            elif fmt == 1:
                x = struct.unpack("b", b)[0] << 8
            elif fmt == 2:
                x = struct.unpack("<H", b)[0] - 32768
            elif fmt == 3:
                x = struct.unpack("<h", b)[0]
            elif fmt == 4:
                x = (struct.unpack("<I", b)[0] - 2147483648) >> 16
            else:
                x = struct.unpack("<i", b)[0] >> 16
            v.append(x)
        if ch == 1:
            v.append(v[0])
        out.append(v)
    return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("port", type=int)
    ap.add_argument("--seconds", type=float, default=5)
    ap.add_argument("--wav")
    ap.add_argument("--log")
    ap.add_argument("--rate", type=int, default=48000)
    ap.add_argument("--channels", type=int, default=2)
    ap.add_argument("--format", type=int, default=3)
    ap.add_argument("--no-audio", action="store_true")
    ap.add_argument("--offer-only", action="store_true")
    ap.add_argument("--no-set-format", action="store_true",
                    help="enable without SetFormat: QEMU's defaults")
    ap.add_argument("--raw")
    ap.add_argument("--keys", type=int, default=0,
                    help="press this many keys, one per update received")
    a = ap.parse_args()

    c = Conn(a.port)
    ver = c.need(12)
    if not ver.startswith(b"RFB 003."):
        fail("not RFB: %r" % ver)
    c.send(b"RFB 003.008\n")
    n = c.need(1)[0]
    types = c.need(n)
    if 1 not in types:
        fail("no security type None")
    c.send(b"\x01")
    if struct.unpack(">I", c.need(4))[0] != 0:
        fail("security failed")
    c.send(b"\x01")                       # shared
    w, h = struct.unpack(">HH", c.need(4))
    pf = c.need(16)
    bpp = pf[0]
    nlen = struct.unpack(">I", c.need(4))[0]
    c.need(nlen)
    c.keep_raw = True
    c.raw += c.buf

    encs = [ENC_RAW]
    if not a.no_audio:
        encs.append(ENC_QEMU_AUDIO)
    c.send(struct.pack(">BBH", 2, 0, len(encs)) +
           b"".join(struct.pack(">i", e) for e in encs))
    c.send(struct.pack(">BBHHHH", 3, 0, 0, 0, w, h))

    fmt, ch, rate = 3, 2, 44100           # QEMU's defaults
    if not a.no_set_format:
        fmt, ch, rate = a.format, a.channels, a.rate

    pcm = bytearray()    # in the client's format, converted at the end
    nframes = 0
    begun = False
    chunks = []          # [t_ns, first frame, nframes]
    events = []          # [t_ns, "begin"/"end", frame]
    acks = 0
    keys_sent = 0
    updates = 0
    audio_msgs = 0
    t_start = time.monotonic()
    t_end = t_start + a.seconds

    while time.monotonic() < t_end:
        if len(c.buf) == 0:
            c.fill(0.05)
            continue
        t = c.buf[0]
        if t == 0:
            hdr = c.need(4)
            nrect = struct.unpack(">H", hdr[2:4])[0]
            pictures = 0
            for _ in range(nrect):
                x, y, rw, rh, enc = struct.unpack(">HHHHi", c.need(12))
                if enc == ENC_RAW:
                    c.need(rw * rh * bpp // 8)
                    updates += 1
                    pictures += 1
                elif enc == ENC_QEMU_AUDIO:
                    if a.no_audio:
                        fail("an audio ack to a client that did not ask")
                    acks += 1
                    if acks == 1 and not a.offer_only:
                        if not a.no_set_format:
                            c.send(struct.pack(">BBHBBI", 255, 1, 2,
                                               fmt, ch, rate))
                        c.send(struct.pack(">BBH", 255, 1, 0))
                else:
                    fail("unexpected encoding %d" % enc)
            if not pictures:
                continue          # the ack alone: nothing was asked for
            if keys_sent < a.keys:
                keys_sent += 1
                c.send(struct.pack(">BBHI", 4, 1, 0, keys_sent) +
                       struct.pack(">BBHI", 4, 0, 0, keys_sent))
            elif a.keys and updates > a.keys:
                break             # every key answered: the script is done
            c.send(struct.pack(">BBHHHH", 3, 1, 0, 0, w, h))
        elif t == 255:
            sub, op = struct.unpack(">BH", c.need(4)[1:4])
            now = time.monotonic_ns()
            if a.no_audio or a.offer_only:
                fail("audio message %d/%d to a client that did not enable" %
                     (sub, op))
            if sub != 1:
                fail("unknown QEMU submessage %d" % sub)
            audio_msgs += 1
            if op == 1:
                events.append([now, "begin", nframes])
                begun = True
            elif op == 0:
                events.append([now, "end", nframes])
                begun = False
            elif op == 2:
                ln = struct.unpack(">I", c.need(4))[0]
                if ln % (FMT_BYTES[fmt] * ch):
                    fail("data length %d is not whole frames" % ln)
                pcm += c.need(ln)
                if not begun:
                    fail("data outside begin..end")
                nf = ln // (FMT_BYTES[fmt] * ch)
                chunks.append([now, nframes, nf])
                nframes += nf
            else:
                fail("unknown audio op %d" % op)
        elif t == 2:
            c.need(1)                     # bell
        elif t == 3:
            c.need(4)
            c.need(struct.unpack(">I", c.need(4))[0])
        else:
            fail("unknown server message %d" % t)

    c.s.close()
    frames = to_s16(pcm, fmt, ch)

    if a.wav:
        wf = wave.open(a.wav, "wb")
        wf.setnchannels(2)
        wf.setsampwidth(2)
        wf.setframerate(rate)
        wf.writeframes(b"".join(struct.pack("<hh", l, r) for l, r in frames))
        wf.close()
    if a.log:
        with open(a.log, "w") as f:
            json.dump({"rate": rate, "format": fmt, "channels": ch,
                       "chunks": chunks, "events": events, "acks": acks,
                       "updates": updates, "t_start_ns": int(t_start * 1e9)},
                      f)
    if a.raw:
        with open(a.raw, "wb") as f:
            f.write(c.raw)

    print("client: %d updates, %d acks, %d audio messages, %d frames "
          "(%.2f s at %d Hz), %d begin, %d end" %
          (updates, acks, audio_msgs, len(frames), len(frames) / rate, rate,
           sum(1 for e in events if e[1] == "begin"),
           sum(1 for e in events if e[1] == "end")))
    if a.no_audio or a.offer_only:
        if audio_msgs or (a.no_audio and acks):
            fail("audio leaked to a client that did not want it")
        print("client: no audio, as asked")


if __name__ == "__main__":
    main()
