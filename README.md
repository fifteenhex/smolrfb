# smolrfb
Header only library for serving a framebuffer over RFB (VNC)

## Sound

QEMU's audio extension (pseudo-encoding -259), which gtk-vnc viewers --
virt-viewer, GNOME Connections -- play. `smolrfb_audio_push()` sends
interleaved stereo S16 to every viewer that enabled it, converted to the
format each asked for; a viewer that never lists -259 gets exactly the byte
stream it got before (checked byte for byte).

`smolrfb_audio.h` is the part that makes it sound right when the samples
come from somebody else's clock: a jitter buffer and a windowed-sinc
resampler whose ratio is steered by the buffer's fill, with fades for
starting, stopping and gaps. `A4000-AUDIO.md` is what a device has to post
for it (written for the A4000 card).

`make check-audio` runs the whole path against a simulated device at a
wrong clock with scheduling jitter, records it with a Python viewer
(`smolrfb_audioclient.py`, standard library only) and measures clicks,
dropouts, pitch, drift and latency (`smolrfb_audiocheck.py`). About 35
seconds; it needs only NOLIBCDIR and NOLIBCEXTDIR.
