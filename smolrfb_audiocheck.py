#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""smolrfb_audiocheck.py - is what the viewer got any good?

    smolrfb_audiocheck.py <tone|tone2|bursts|gap|stall|drop> <ppm> <wav> <client.json> <tb.out>

tone2 is the tone as heard by a second viewer that asked for a different
rate, which smolrfb converts linearly: only its steady right channel is
judged for clicks.

Reads what smolrfb_audioclient.py recorded and what smolrfb_audiotb
printed, and measures, for the mode the test ran in:

  clicks    every channel against a LOCAL SINUSOID: over each block of
            128 samples fit x[n+1] + x[n-1] = 2 cos(w) x[n] and report
            the largest residual. A clean sine, swept or not, leaves a
            few LSB of rounding; a click, a dropped or repeated sample,
            or a skip leaves hundreds. This is a sample-to-sample jump
            test that knows what jump the signal itself allows.
  dropouts  5 ms blocks of the steady tone whose level falls below half
            the median: a buffer that ran dry, however well faded.
  pitch     the 997 Hz tone's frequency in half-second windows, by
            interpolated zero crossings, against 997 * (1 + ppm/1e6) --
            the card's clock is wrong, so the right answer is the WRONG
            pitch, exactly as a real Amiga with that crystal plays it.
  jitter    when each data message arrived against when it was due: the
            buffer a viewer needs so that it never runs dry itself.
  latency   (bursts) from the moment the card made a burst's first frame
            to the moment the viewer had it.

Prints the numbers, then "audiocheck <mode> ok" or what failed.
"""

import array
import json
import math
import sys
import wave

CLICK_LSB = 64          # residual allowed; half scale is 16384
EDGE_LSB = 600          # at a deliberate 3 ms fade: the envelope's own share
SETTLE_S = 3.0          # the start: the stream fades in, the loop wakes
STEADY_S = 15.0         # by when the loop must have learnt the card's clock
PITCH_PPM = 50          # |mean error| allowed once steady
WOBBLE_CENTS = 0.2      # peak to peak allowed between windows once steady
LEARN_PPM = 400         # worst error while learning, beyond the drift itself


def load_wav(path):
    w = wave.open(path, "rb")
    rate = w.getframerate()
    d = array.array("h", w.readframes(w.getnframes()))
    if sys.byteorder == "big":
        d.byteswap()
    return rate, d[0::2], d[1::2]


def residual_max(x, lo, hi):
    """Largest local-sinusoid residual in x[lo:hi] and where."""
    worst, where = 0.0, lo
    B = 128
    n = lo + 1
    while n + B + 1 < hi:
        sxx = 0.0
        sxy = 0.0
        for i in range(n, n + B):
            xi = x[i]
            sxx += xi * xi
            sxy += xi * (x[i + 1] + x[i - 1])
        c2 = sxy / sxx if sxx > 0 else 0.0     # 2 cos(w)
        for i in range(n, n + B):
            r = abs(x[i + 1] + x[i - 1] - c2 * x[i])
            if r > worst:
                worst, where = r, i
        n += B
    return worst, where


def freq_windows(x, rate, lo, hi, win):
    """Frequency of x in windows of win samples, by zero crossings."""
    out = []
    for s in range(lo, hi - win, win):
        ups = []
        for i in range(s, s + win - 1):
            a, b = x[i], x[i + 1]
            if a < 0 <= b:
                ups.append(i + a / (a - b))
        if len(ups) > 2:
            out.append((s / rate, (len(ups) - 1) * rate / (ups[-1] - ups[0])))
    return out


def block_levels(x, lo, hi, blk):
    lv = []
    for s in range(lo, hi - blk, blk):
        lv.append((s, max(abs(v) for v in x[s:s + blk])))
    return lv


def main():
    global CLICK_LSB, EDGE_LSB
    mode, ppm, wavp, logp, tbp = sys.argv[1], float(sys.argv[2]), \
        sys.argv[3], sys.argv[4], sys.argv[5]
    rate, L, R = load_wav(wavp)
    log = json.load(open(logp))
    # A second viewer at another rate gets smolrfb's crude linear
    # conversion: judge its steady tone, not what that does to a sweep.
    second = mode == "tone2"
    if second:
        mode = "tone"
    quiet_lsb = 8
    if log["format"] in (0, 1):
        # eight bits: a step of the format is 256 of ours
        CLICK_LSB, EDGE_LSB, quiet_lsb = 3 * 256, EDGE_LSB + 3 * 256, 256
    tb = open(tbp).read().split("\n")
    fails = []
    n = len(R)
    print("%s: %d frames, %.2f s at %d Hz" % (mode, n, n / rate, rate))

    summary = [l for l in tb if l.startswith("summary")]
    if not summary:
        fails.append("no summary from the server")
    else:
        kv = summary[0].split()[1:]
        st = dict(zip(kv[0::2], kv[1::2]))
        print("server: underruns %s skips %s overflows %s stops %s "
              "resyncs %s stalls %s, final correction %s ppm" %
              (st["underruns"], st["skips"], st["overflows"], st["stops"],
               st["resyncs"], st["stalls"], st["corr_ppm"]))
        want_stops = 1 if mode == "gap" else 0
        # a lost frame is a discontinuity: faded out and back in
        want_under = 1 if mode in ("gap", "drop") else 0
        want_skips = 1 if mode == "stall" else 0
        if int(st["underruns"]) != want_under:
            fails.append("%s underruns, wanted %d" % (st["underruns"], want_under))
        if int(st["stops"]) != want_stops:
            fails.append("%s stops, wanted %d" % (st["stops"], want_stops))
        if int(st["skips"]) != want_skips:
            fails.append("%s skips, wanted %d" % (st["skips"], want_skips))
        if int(st["overflows"]):
            fails.append("the ring overflowed")
        if int(st["resyncs"]) != (1 if mode == "drop" else 0):
            fails.append("%s resyncs" % st["resyncs"])

    fills = []
    for l in tb:
        if l.startswith("t "):
            kv = l.split()
            d = dict(zip(kv[0::2], kv[1::2]))
            fills.append((int(d["t"]), int(d["fill_min_ms"]),
                          int(d["fill_max_ms"]), int(d["corr_ppm"])))
    if fills:
        late = [f for f in fills if f[0] > SETTLE_S] or fills
        print("jitter buffer: %d..%d ms over the run, %d..%d ms once settled; "
              "correction %+d ppm at the end" %
              (min(f[1] for f in fills), max(f[2] for f in fills),
               min(f[1] for f in late), max(f[2] for f in late), fills[-1][3]))

    begins = sum(1 for e in log["events"] if e[1] == "begin")
    ends = sum(1 for e in log["events"] if e[1] == "end")
    want = (2, 1) if mode == "gap" else (1, 0)
    print("stream: %d begin, %d end" % (begins, ends))
    if (begins, ends) != want:
        fails.append("begin/end %d/%d, wanted %d/%d" % (begins, ends) + want)

    # Arrival jitter: lateness against the stream's own schedule, per run
    # of data between begin and end.
    chunks = log["chunks"]
    lat = []
    starts = [e[2] for e in log["events"] if e[1] == "begin"]
    for k, st0 in enumerate(starts):
        end = starts[k + 1] if k + 1 < len(starts) else 1 << 62
        seg = [c for c in chunks if st0 <= c[1] < end]
        if not seg:
            continue
        due = [c[0] - (c[1] - st0) * 1e9 / rate for c in seg]
        base = min(due)
        lat.extend((d - base) / 1e6 for d in due)
    if lat:
        lat.sort()
        gaps = [(chunks[i][0] - chunks[i - 1][0]) / 1e6 for i in range(1, len(chunks))]
        print("arrival: %d messages, mean %.1f ms of audio each; lateness "
              "p50 %.1f p99 %.1f max %.1f ms; longest gap %.1f ms" %
              (len(chunks), sum(c[2] for c in chunks) / len(chunks) * 1000 / rate,
               lat[len(lat) // 2], lat[int(len(lat) * 0.99)], lat[-1],
               max(gaps) if gaps else 0))

    lo = int(SETTLE_S * rate)
    if mode in ("tone", "gap", "stall", "drop"):
        blk = rate // 200
        lv = block_levels(R, int(0.02 * rate), n, blk)
        med = sorted(v for _, v in lv)[len(lv) // 2]
        dips = [s for s, v in lv if v < med / 2]
        # the gap mode's own silence is one dropout, reported as such
        runs = []
        for s in dips:
            if runs and s - runs[-1][1] <= blk:
                runs[-1][1] = s
            else:
                runs.append([s, s])
        for r in runs:
            r[1] += blk
        print("dropouts: %d (level under half of %d for a 5 ms block)%s" %
              (len(runs), med, "".join(" %.3f..%.3f s" % (a / rate, b / rate)
                                        for a, b in runs[:4])))
        if len(runs) != (1 if mode == "gap" else 0) and \
                not (mode in ("stall", "drop") and len(runs) <= 1):
            fails.append("%d dropouts" % len(runs))
        if mode == "drop" and not runs:
            # the dip is too short to be a dropout: find it by level
            i = min(range(len(lv)), key=lambda i: lv[i][1])
            runs = [[lv[i][0] - blk, lv[i][0] + 2 * blk]]
            print("lost frame: faded at %.3f s, lowest level %d" %
                  (lv[i][0] / rate, lv[i][1]))
        if mode == "stall" and not runs:
            # the skip is where the stream resumed after the longest wait
            i = max(range(1, len(chunks)),
                    key=lambda i: chunks[i][0] - chunks[i - 1][0])
            runs = [[chunks[i][1], chunks[i][1] + int(0.006 * rate)]]
            print("skip: crossfaded at %.3f s" % (runs[0][0] / rate))

        # Clicks everywhere but within 10 ms of a dropout's edges, where
        # the fades are; those get a looser limit that a held sample or a
        # step would still fail by an order of magnitude.
        edge = int(0.010 * rate)
        cuts = [int(0.02 * rate)]
        for a, b in runs:
            cuts += [a - edge, a + edge, b - edge, b + edge]
        cuts.append(n)
        for name, x in (("right", R),) + ((("left (sweep)", L),) if not second else ()):
            body, edges = (0, 0), (0, 0)
            for k in range(0, len(cuts) - 1):
                lo_, hi_ = cuts[k], cuts[k + 1]
                if hi_ - lo_ < 300:
                    continue
                r = residual_max(x, lo_, hi_)
                if k % 2 == 0:
                    body = max(body, r)
                else:
                    edges = max(edges, r)
            print("clicks: %s worst local-sine residual %.0f LSB at %.3f s "
                  "(limit %d)%s" % (name, body[0], body[1] / rate, CLICK_LSB,
                                    "; at the fades %.0f LSB (limit %d)" %
                                    (edges[0], EDGE_LSB) if runs else ""))
            if body[0] > CLICK_LSB:
                fails.append("a click on the %s at %.3f s" % (name, body[1] / rate))
            # A skip crossfades two different moments of the sweep, which
            # beat for 10 ms whatever is done; only the steady tone, the
            # same frequency on both sides, can say whether it was a cut.
            if edges[0] > EDGE_LSB and not (mode == "stall" and x is L):
                fails.append("a hard edge on the %s at %.3f s" % (name, edges[1] / rate))

        fw = freq_windows(R, rate, lo, n, rate // 2)
        if mode in ("gap", "stall", "drop"):
            # windows that straddle the gap measure the gap, not the pitch
            fw = [f for f in fw if not any(a / rate - 1 < f[0] < b / rate + 0.5
                                           for a, b in runs)]
        exp = 997.0 * (1 + ppm * 1e-6)
        allw = [(t, (f / exp - 1) * 1e6) for t, f in fw]
        steady = [(t, e) for t, e in allw if t >= STEADY_S]
        settle = 0.0
        for t, e in allw:
            if abs(e) > 100:
                settle = t + 0.5
        worst = max(abs(e) for _, e in allw)
        print("pitch: expected %.3f Hz (997 Hz on the card's clock); from "
              "%.0f s worst %+.0f ppm, within 100 ppm for good from %.1f s" %
              (exp, SETTLE_S, max(allw, key=lambda v: abs(v[1]))[1], settle))
        if worst > abs(ppm) + LEARN_PPM:
            fails.append("pitch %.0f ppm off while learning" % worst)
        if steady:
            errs = [e for _, e in steady]
            mean = sum(errs) / len(errs)
            cents = [1200 * math.log2(1 + e * 1e-6) for e in errs]
            wob = max(cents) - min(cents)
            print("pitch from %.0f s: %d windows, mean error %+.1f ppm, "
                  "range %+.0f..%+.0f ppm, wobble %.3f cents peak to peak" %
                  (STEADY_S, len(errs), mean, min(errs), max(errs), wob))
            if abs(mean) > PITCH_PPM:
                fails.append("pitch off by %.0f ppm" % mean)
            if wob > WOBBLE_CENTS:
                fails.append("pitch wobbles %.2f cents" % wob)

    if mode == "bursts":
        markers = [tuple(int(v) for v in l.split()[1:3]) for l in tb
                   if l.startswith("marker")]
        thr = 16384 * 0.02
        onsets = []
        quiet = 0
        for i in range(n):
            if abs(R[i]) > thr:
                if quiet > 0.05 * rate:
                    onsets.append(i)
                quiet = 0
            else:
                quiet += 1
        # Bursts are 500 ms apart and latency is far less, so a burst's
        # marker is the last one made before the viewer had it.
        lats = []
        for m in onsets:
            for c in chunks:
                if c[1] <= m < c[1] + c[2]:
                    made = [g for _, g in markers if g <= c[0]]
                    if made:
                        lats.append((c[0] - made[-1]) / 1e6)
                    break
        lats = lats[2:]      # settle
        if not lats:
            fails.append("no bursts found")
        else:
            print("latency card -> viewer: %d bursts, min %.1f mean %.1f "
                  "max %.1f ms" % (len(lats), min(lats), sum(lats) / len(lats),
                                    max(lats)))
            if max(lats) > 150 or min(lats) < 0:
                fails.append("latency out of bounds")
        # Inside each burst, clear of its 2 ms edges, it is a sine; between
        # bursts it is silence and must stay within a few LSB of it.
        body = (0, 0)
        quiet_max = 0
        blen = int(0.1 * rate * 1.0)
        for k, m in enumerate(onsets):
            body = max(body, residual_max(R, m + int(0.004 * rate),
                                          m + blen - int(0.004 * rate)))
            nxt = onsets[k + 1] if k + 1 < len(onsets) else n
            seg = R[m + blen + int(0.004 * rate):nxt - int(0.004 * rate)]
            if len(seg):
                quiet_max = max(quiet_max, max(abs(v) for v in seg))
        print("clicks: worst local-sine residual inside bursts %.0f LSB at "
              "%.3f s; between bursts at most %d LSB" %
              (body[0], body[1] / rate, quiet_max))
        if body[0] > CLICK_LSB:
            fails.append("a click at %.3f s" % (body[1] / rate))
        if quiet_max > quiet_lsb:
            fails.append("noise between bursts: %d LSB" % quiet_max)

    if fails:
        for f in fails:
            print("FAIL:", f)
        sys.exit(1)
    print("audiocheck %s ok" % mode)


if __name__ == "__main__":
    main()
