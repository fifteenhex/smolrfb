# A4000 sound into host memory: the card side

What the A4000 card has to do so that the host tool (`smol68kctl a4k`) can
play Paula through VNC. The host half is in this repo: `smolrfb.h` (QEMU's
audio extension) and `smolrfb_audio.h` (the jitter buffer and the adaptive
resampler). `smolrfb_audiotb.c` simulates exactly the card described here
and its `host_read()` is the reference reader; `make check-audio` runs it.

Bandwidth is trivial (443 KB/s), so every choice below is the simplest
robust one, not the cheapest.

## 1. What is sampled

`paula8364` already mixes. `aud_left` and `aud_right` (`paula_audio.sv`)
are signed 16-bit, in the chipset clock domain:

    aud_left  = s8(AUD0) * vol0 + s8(AUD3) * vol3     (0 and 3 left)
    aud_right = s8(AUD1) * vol1 + s8(AUD2) * vol2     (1 and 2 right)

with `vol` 0..64 (bit 6 of AUDxVOL saturates to 64) and a channel that is
modulating another left out. Range -16384..+16256. They are unconnected
in `a4k_chipset.sv` today (`.aud_left(), .aud_right()`): bring them out.

Hard panning is the Amiga's own; the host does not remix.

## 2. Sample rate and format: integrate and dump over 64 colour clocks

In the chipset clock, on every `cck` (one master clock in eight), add
`aud_left` and `aud_right` into two accumulators. Every **64** colour
clocks, emit one frame and clear:

    L = sum_left  >>> 5      // sum / 64 * 2: the mean, scaled to full s16
    R = sum_right >>> 5

* **Rate = f_chipset / 512.** At this card's 28.358 MHz MMCM that is
  **55386.72 Hz**; a true PAL clock (28.37516 MHz) would give 55420.23 Hz.
  Above everything Paula can play (DMA tops out near 28.8 kHz), and the
  host resamples to whatever the viewer asked for.
* **The mean, not a point sample.** Paula's output is a staircase; a
  boxcar over the frame period is its exact integral, and the boxcar is the
  anti-alias filter (first null at 55.4 kHz, -1.9 dB at 20 kHz). Point
  sampling would fold every step edge of a 28 kHz channel into the audible
  band.
* **No overflow, no clipping:** |sum| <= 16384 * 64, so `>>> 5` lands in
  -32768..+32512. Accumulators are 22 bits signed.
* 64 is chosen so the divide is a shift. Nothing else depends on it; if it
  changes, the host's nominal rate (section 5) changes with it.

## 3. Into host memory: a ring of self-describing slots

One frame every 18 us crosses into the CPU clock (a toggle handshake over a
32-bit holding register is plenty, or the scanout's line-buffer pattern),
then goes out through a memarb port as a posted write, like `a4k_scanout`.

**Region:** `hm_base + AUD_OFF`, **65536 slots of 8 bytes = 512 KiB**,
1.18 s of sound. Suggested default `AUD_OFF = 0x0F200000` (clear of
`FB_OFF` 0x0F000000 + 0x140000, `A4K_XFER_OFF` and `A4K_FDD_AREA`); check
it against `hm_size` the way `fb_fits` does and write nothing if it does
not fit.

**Slot:** frame number `n` (a free-running 32-bit count of frames made)
goes to slot `n % 65536`, as ONE aligned 64-bit little-endian write with
all eight strobes:

    bits 15:0    L, signed 16
    bits 31:16   R, signed 16
    bits 63:32   n, the frame's own number

That third field is the whole design. The host never needs to know where
the card's write pointer is, nor trust any ordering between the slot
writes and a register read across PCIe: **a slot whose number is the one
the host expects is complete and current**, because it arrived in a single
8-byte write; anything else is not there yet. It also makes a lost frame,
an overrun and a stopped card visible from the data alone.

* Write frames in order. Never stall the chipset for this: if the memory
  port is busy, queue (a 32-frame FIFO is 0.6 ms of slack, against a write
  that takes microseconds). If the FIFO overflows anyway, drop the frame,
  **still advance n**, and count it (`lost`, below). The host detects the
  hole and steps over it.
* The count is not reset by enable, only by the card's `rst`, so a host
  that restarts does not see old frames reappear as new ones.

## 4. Registers

One register is enough, and HM index 0x1F is the last free one on that page
(check this against the board top before taking it):

    HM 0x1F  AUD   write  [31:12] AUD_OFF (4 KiB aligned)  [0] enable
                   read   [63:32] n, frames made so far
                          [31:12] AUD_OFF
                          [11:4]  lost, frames dropped (saturating)
                          [0]     enable

`n` in the register is only for starting up and for diagnostics; the data
path never reads it.

## 5. The host's side (for reference: this repo implements it)

Start:

1. Fill the ring so that no slot can match: slot `k` gets number
   `n0 - 65536 + k` (one lap behind) for `n0` = the register's `n`.
2. Set `AUD_OFF`, enable. Start reading at `rd = n0`.

Every round of the host loop (`a4k_view_run`, at most every 20 ms), read
slot `rd % 65536` as one 64-bit load from the mapping, and:

* its number == `rd`: a frame. Take it, `rd++`, go on.
* its number is AHEAD of `rd` (signed 32-bit difference > 0): the host fell
  more than a ring behind. `rd` = that number, call
  `smolrfb_apipe_discont()`, go on.
* otherwise, look at slot `rd + 64`: if that holds frame `rd + 64`, frame
  `rd` was lost on the card. `rd++`, discont, go on. If not, frame `rd`
  simply is not here yet: stop for this round.

Then `smolrfb_apipe_in()` with what was read and `smolrfb_apipe_serve()`.

**How the host knows the card's sample clock: it does not need to,
beyond the nominal figure.** `smolrfb_apipe_init(&p, 28358000.0 / 512,
48000, 60)` gives the resampler the nominal 55386.72 Hz; the real rate --
off by the MMCM's error, the crystal's, and the host clock's own -- is
learnt within about ten seconds by the loop that holds the jitter buffer's
fill (it tracks +/-0.1% and has authority to 0.5%), and the numbered slots
let anyone measure it outright: `delta n / delta t` over a minute.

## 6. Things the host loop must keep in mind

* **The loop's longest gap must stay under the jitter buffer (60 ms).**
  The current `a4k_view_run` waits up to 20 ms in `smolrfb_poll`, which is
  fine, but `grab()` through the BAR (`fb == NULL`) is ~280k MMIO reads per
  frame and would starve the sound; read the ring between line batches
  there, or require the mapping for audio.
* `smolrfb_audio.h` uses `clock_gettime()`; under glibc include `<time.h>`
  after `slop_smolrfb.h`.
* Viewers that never ask for audio (anything but gtk-vnc so far) see no
  change at all; run the pipeline anyway so the buffer is fresh when one
  does.

## 7. Not done, on purpose

* The A4000's output filters -- the fixed RC low-pass and the LED filter
  switched by CIA-A PRA bit 1 -- are not modelled. If wanted, the LED state
  can go in a spare register bit and the filter can run on the host.
* No audio *input* (Paula has none; the QEMU extension has none either).
