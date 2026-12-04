// SPDX-License-Identifier: GPL-3.0-or-later

#ifndef _SMOLRFB_H
#define _SMOLRFB_H

/*
 * smolrfb - a small RFB (VNC) server for putting a framebuffer on a wire.
 *
 * A single header that builds with nolibc. Upstream nolibc has no
 * sockets so those come from nolibc-extensions; force include both
 * before this header:
 *
 *	-include $(NOLIBCDIR)/nolibc.h
 *	-include $(NOLIBCEXTDIR)/include/nolibc-extensions.h
 *
 * RFB 3.3/3.7/3.8, security type 1 (none), raw encoding only, several
 * clients at once. The framebuffer is 32bpp 0x00RRGGBB in host order and
 * pixels are converted to whatever true colour format the client asks
 * for. Damage is tracked per client as one bounding box. Key and pointer
 * events go to callbacks, or are dropped.
 *
 * No zlib, because nolibc has none, so everything goes raw; a full
 * 1024x768 frame is 3MB, which loopback shrugs at. No palette formats.
 * No encryption or authentication: bind to loopback and tunnel over ssh.
 *
 * Not threaded. One thread calls smolrfb_poll() in a loop.
 *
 * Sound goes out through QEMU's audio extension (pseudo-encoding -259),
 * which gtk-vnc viewers speak; see smolrfb_audio_push(). A client that
 * does not list -259 sees exactly the byte stream it saw before.
 */

#include <linux/in.h>
#include <linux/tcp.h>

/* The kernel defines it the same way, but not in a uapi header */
#ifndef SOCK_NONBLOCK
#define SOCK_NONBLOCK O_NONBLOCK
#endif

#define SMOLRFB_MAX_CLIENTS	8
#define SMOLRFB_INBUF_SZ	512
#define SMOLRFB_OUTBUF_MIN	(1 << 16)
#define SMOLRFB_NAME_SZ		128
#define SMOLRFB_MAX_DIM		16384

/* client-to-server message types we care about */
#define SMOLRFB_MSG_SET_PIXEL_FORMAT	0
#define SMOLRFB_MSG_SET_ENCODINGS	2
#define SMOLRFB_MSG_FB_UPDATE_REQ	3
#define SMOLRFB_MSG_KEY			4
#define SMOLRFB_MSG_POINTER		5
#define SMOLRFB_MSG_CUT_TEXT		6
#define SMOLRFB_MSG_QEMU		255

#define SMOLRFB_ENC_RAW			0

/*
 * QEMU's audio extension, as QEMU's own ui/vnc.c serves it (that file is
 * the reference; there is no other written spec).
 *
 * A client lists pseudo-encoding -259 in SetEncodings; the server
 * acknowledges with a FramebufferUpdate holding one rectangle of that
 * encoding and no payload. Then, client to server, all big-endian:
 *
 *	u8 255, u8 1, u16 0				enable
 *	u8 255, u8 1, u16 1				disable
 *	u8 255, u8 1, u16 2, u8 fmt, u8 channels, u32 freq	set format
 *
 * fmt 0..5 is U8 S8 U16 S16 U32 S32, channels 1 or 2, freq at most
 * 48000. Server to client:
 *
 *	u8 255, u8 1, u16 1				begin
 *	u8 255, u8 1, u16 2, u32 length, length bytes	data
 *	u8 255, u8 1, u16 0				end
 *
 * The samples in a data message are interleaved and LITTLE-endian
 * whatever the wire order of the headers (QEMU fixes big_endian = false
 * in the client's audsettings). Until it says otherwise a client gets
 * what QEMU defaults to: S16, two channels, 44100 Hz.
 */
#define SMOLRFB_ENC_QEMU_AUDIO		((uint32_t) -259)
/* DesktopSize: the server may change the framebuffer's size, announced as
   an empty rectangle of this encoding carrying the new width and height. */
#define SMOLRFB_ENC_DESKTOP_SIZE	((uint32_t) -223)
/* Cursor (RichCursor): the server's own cursor image, which the viewer
   draws in place of its local one -- sent fully transparent when the
   server wants the viewer's cursor hidden (smolrfb_hide_cursor()), so a
   machine that draws its own pointer shows only that. */
#define SMOLRFB_ENC_RICH_CURSOR		((uint32_t) -239)
/* QEMU's pointer type change: an empty rectangle whose x says absolute
   (1) or relative (0); in relative mode the client sends each motion as
   0x7FFF + dx, 0x7FFF + dy (qemu ui/vnc.c pointer_event), and gtk-vnc
   viewers grab the pointer to do it. smolrfb_pointer_relative(). */
#define SMOLRFB_ENC_POINTER_TYPE	((uint32_t) -257)
#define SMOLRFB_QEMU_AUDIO		1	/* the submessage, both ways */
#define SMOLRFB_QAUD_ENABLE		0	/* client */
#define SMOLRFB_QAUD_DISABLE		1
#define SMOLRFB_QAUD_SET_FORMAT		2
#define SMOLRFB_QAUD_END		0	/* server */
#define SMOLRFB_QAUD_BEGIN		1
#define SMOLRFB_QAUD_DATA		2

enum smolrfb_audio_fmt {
	SMOLRFB_AUDIO_U8,
	SMOLRFB_AUDIO_S8,
	SMOLRFB_AUDIO_U16,
	SMOLRFB_AUDIO_S16,
	SMOLRFB_AUDIO_U32,
	SMOLRFB_AUDIO_S32,
};

#define SMOLRFB_AUDIO_MAX_FREQ		48000

/*
 * The socket is non-blocking and a client can dribble the version string
 * a byte at a time, so the handshake has to be a state machine.
 */
enum smolrfb_cstate {
	SMOLRFB_C_VERSION,
	SMOLRFB_C_SECURITY,
	SMOLRFB_C_INIT,
	SMOLRFB_C_READY,
	SMOLRFB_C_DEAD,
};

/* Input from a viewer. Either callback may be NULL. */
struct smolrfb_input {
	void (*key)(void *user, uint32_t keysym, int down);
	/* buttons is the RFB mask: bit 0 left, 1 middle, 2 right, 3/4 wheel */
	void (*pointer)(void *user, int x, int y, unsigned int buttons);
	/* the same, with the client's index: a server that turns absolute
	   VNC positions into relative motion needs each client's last
	   position, or a second viewer's moves jump. Used instead of
	   pointer when set. */
	void (*pointer_c)(void *user, int client, int x, int y, unsigned int buttons);
	void *user;
};

struct smolrfb_client {
	int fd;
	enum smolrfb_cstate st;
	int rfb_minor;		/* 3, 7 or 8 */

	uint8_t in[SMOLRFB_INBUF_SZ];
	size_t in_n;

	uint8_t *out;
	size_t out_n, out_cap;

	/* What the client asked for, which is not necessarily what we have */
	uint8_t pf_bpp, pf_depth, pf_big, pf_true;
	uint16_t pf_rmax, pf_gmax, pf_bmax;
	uint8_t pf_rsh, pf_gsh, pf_bsh;
	int pf_native;		/* exactly our 0x00RRGGBB little-endian */

	/* Pending damage, one bounding box, plus an unanswered request */
	int dmg_x0, dmg_y0, dmg_x1, dmg_y1;
	int req_pending;
	int req_incremental;

	/*
	 * Bytes of an over-long ClientCutText still to be discarded. A
	 * clipboard bigger than `in` never fits, and waiting for it wedges
	 * the parser: read() gets a zero-length request and returns 0,
	 * which is indistinguishable from the client hanging up.
	 */
	uint32_t drop;

	/*
	 * QEMU audio. au_offered: listed -259, so 255/1 messages are legal.
	 * au_on: sent enable, so it gets data. au_begun: it was sent begin
	 * and not end since. au_gen orders the enables, so the first
	 * client decides the stream's rate.
	 */
	uint8_t au_offered, au_on, au_begun;
	/* DesktopSize: listed it; owed an announcement of a new size */
	uint8_t ds_offered, ds_pending;
	/* Cursor: listed it; owed the (transparent) cursor. Pointer type:
	   listed it; owed the mode; the mode it was last told (1 relative) */
	uint8_t cur_offered, cur_pending;
	uint8_t pt_offered, pt_pending, pt_rel;
	uint8_t au_fmt, au_ch;
	uint32_t au_freq;
	uint32_t au_gen;
	/* For a client whose rate is not the stream's: see smolrfb_audio_push */
	uint64_t au_pos;
	int16_t au_prev[2];
	uint32_t au_rate;	/* the stream's rate at the last push */
	uint32_t au_dropped;	/* data messages not sent: client too far behind */

	const char *why;	/* why it died, for the log */
};

/*
 * Mark a client dead and say why. "client gone" on its own cannot tell
 * a clean disconnect from a protocol refusal from a bug in here.
 */
#define smolrfb_die(_c, _reason)			\
	do {						\
		(_c)->why = (_reason);			\
		(_c)->st = SMOLRFB_C_DEAD;		\
	} while (0)

struct smolrfb {
	int listen_fd;
	int w, h;
	char name[SMOLRFB_NAME_SZ];
	const uint32_t *fb;
	struct smolrfb_input input;
	struct smolrfb_client cl[SMOLRFB_MAX_CLIENTS];
	int nclients;
	uint32_t au_gen;
	int hide_cursor;	/* smolrfb_hide_cursor() */
	int want_rel;		/* smolrfb_pointer_relative() */
};

static inline void smolrfb_client_kill(struct smolrfb_client *c)
{
	if (c->fd >= 0)
		close(c->fd);
	c->fd = -1;

	free(c->out);
	c->out = NULL;
	c->out_n = c->out_cap = 0;

	c->st = SMOLRFB_C_DEAD;
	fprintf(stderr, "smolrfb: client gone -- %s\n",
		c->why ? c->why : "no reason recorded");
}

/* Wire order is big-endian, and nothing in the messages is aligned */
static inline uint16_t smolrfb_get16(const uint8_t *p)
{
	return (uint16_t) ((p[0] << 8) | p[1]);
}

static inline uint32_t smolrfb_get32(const uint8_t *p)
{
	return ((uint32_t) p[0] << 24) | ((uint32_t) p[1] << 16) |
	       ((uint32_t) p[2] << 8) | p[3];
}

static inline void smolrfb_out_reserve(struct smolrfb_client *c, size_t n)
{
	size_t cap;
	uint8_t *p;

	if (c->out_n + n <= c->out_cap)
		return;

	cap = c->out_cap ? c->out_cap : SMOLRFB_OUTBUF_MIN;
	while (cap < c->out_n + n)
		cap *= 2;

	p = realloc(c->out, cap);
	/* out of memory: drop the client, not the server */
	if (!p) {
		smolrfb_die(c, "out of memory growing the output buffer");
		return;
	}

	c->out = p;
	c->out_cap = cap;
}

static inline void smolrfb_out_put(struct smolrfb_client *c, const void *p,
				   size_t n)
{
	smolrfb_out_reserve(c, n);
	if (c->st == SMOLRFB_C_DEAD)
		return;

	memcpy(c->out + c->out_n, p, n);
	c->out_n += n;
}

static inline void smolrfb_out_u8(struct smolrfb_client *c, uint8_t v)
{
	smolrfb_out_put(c, &v, 1);
}

static inline void smolrfb_out_u16(struct smolrfb_client *c, uint16_t v)
{
	uint8_t b[2] = { (uint8_t) (v >> 8), (uint8_t) v };

	smolrfb_out_put(c, b, 2);
}

static inline void smolrfb_out_u32(struct smolrfb_client *c, uint32_t v)
{
	uint8_t b[4] = { (uint8_t) (v >> 24), (uint8_t) (v >> 16),
			 (uint8_t) (v >> 8), (uint8_t) v };

	smolrfb_out_put(c, b, 4);
}

static inline void smolrfb_client_reset_damage(struct smolrfb_client *c)
{
	c->dmg_x0 = c->dmg_y0 = 1 << 30;
	c->dmg_x1 = c->dmg_y1 = -1;
}

static inline void smolrfb_client_damage(struct smolrfb_client *c,
					 int x0, int y0, int x1, int y1)
{
	if (x0 < c->dmg_x0)
		c->dmg_x0 = x0;
	if (y0 < c->dmg_y0)
		c->dmg_y0 = y0;
	if (x1 > c->dmg_x1)
		c->dmg_x1 = x1;
	if (y1 > c->dmg_y1)
		c->dmg_y1 = y1;
}

static inline int smolrfb_client_has_damage(const struct smolrfb_client *c)
{
	return c->dmg_x1 > c->dmg_x0 && c->dmg_y1 > c->dmg_y0;
}

/*
 * ServerInit's PixelFormat: 16 bytes of 32bpp depth 24 little-endian
 * true colour, shifts 16/8/0, which is what the framebuffer holds.
 */
static inline void smolrfb_put_pixel_format(struct smolrfb_client *c)
{
	smolrfb_out_u8(c, 32);
	smolrfb_out_u8(c, 24);
	smolrfb_out_u8(c, 0);
	smolrfb_out_u8(c, 1);
	smolrfb_out_u16(c, 255);
	smolrfb_out_u16(c, 255);
	smolrfb_out_u16(c, 255);
	smolrfb_out_u8(c, 16);
	smolrfb_out_u8(c, 8);
	smolrfb_out_u8(c, 0);
	/* padding */
	smolrfb_out_u8(c, 0);
	smolrfb_out_u8(c, 0);
	smolrfb_out_u8(c, 0);
}

/* What a client gets until it asks for something else */
static inline void smolrfb_pf_set_native(struct smolrfb_client *c)
{
	c->pf_bpp = 32;
	c->pf_depth = 24;
	c->pf_big = 0;
	c->pf_true = 1;
	c->pf_rmax = c->pf_gmax = c->pf_bmax = 255;
	c->pf_rsh = 16;
	c->pf_gsh = 8;
	c->pf_bsh = 0;
	c->pf_native = 1;
}

/*
 * Scale each channel of 0x00RRGGBB to the client's max, shift it into
 * place and write bpp/8 bytes in the client's byte order.
 */
static inline void smolrfb_pack_pixels(const struct smolrfb_client *c,
				       const uint32_t *src, size_t npix,
				       uint8_t *dst)
{
	unsigned int bytes = c->pf_bpp / 8u;
	size_t i;

	for (i = 0; i < npix; i++) {
		uint32_t v = src[i];
		uint32_t r = (v >> 16) & 0xff, g = (v >> 8) & 0xff, b = v & 0xff;
		uint32_t px = ((r * c->pf_rmax / 255u) << c->pf_rsh)
			    | ((g * c->pf_gmax / 255u) << c->pf_gsh)
			    | ((b * c->pf_bmax / 255u) << c->pf_bsh);
		unsigned int k;

		for (k = 0; k < bytes; k++)
			dst[i * bytes + k] = (uint8_t)
				(px >> (8 * (c->pf_big ? (bytes - 1 - k) : k)));
	}
}

/* The cursor and pointer-type rectangles a client is owed, inside a
   FramebufferUpdate whose count the caller has already written. */
static inline void smolrfb_send_pseudo(struct smolrfb *s,
				       struct smolrfb_client *c)
{
	if (c->cur_pending) {
		/* one pixel, mask clear: nothing drawn */
		unsigned int b, bytes = c->pf_bpp / 8u;

		smolrfb_out_u16(c, 0);
		smolrfb_out_u16(c, 0);
		smolrfb_out_u16(c, 1);
		smolrfb_out_u16(c, 1);
		smolrfb_out_u32(c, SMOLRFB_ENC_RICH_CURSOR);
		for (b = 0; b < bytes; b++)
			smolrfb_out_u8(c, 0);
		smolrfb_out_u8(c, 0);		/* the mask row */
		c->cur_pending = 0;
	}
	if (c->pt_pending) {
		smolrfb_out_u16(c, (uint16_t) (s->want_rel ? 0 : 1));
		smolrfb_out_u16(c, 0);
		smolrfb_out_u16(c, (uint16_t) s->w);
		smolrfb_out_u16(c, (uint16_t) s->h);
		smolrfb_out_u32(c, SMOLRFB_ENC_POINTER_TYPE);
		c->pt_rel = (uint8_t) (s->want_rel != 0);
		c->pt_pending = 0;
	}
}

static inline void smolrfb_send_update(struct smolrfb *s,
				       struct smolrfb_client *c)
{
	int x0 = c->dmg_x0 < 0 ? 0 : c->dmg_x0;
	int y0 = c->dmg_y0 < 0 ? 0 : c->dmg_y0;
	int x1 = c->dmg_x1 > s->w ? s->w : c->dmg_x1;
	int y1 = c->dmg_y1 > s->h ? s->h : c->dmg_y1;
	int w = x1 - x0, h = y1 - y0;
	unsigned int bytes = c->pf_bpp / 8u;
	size_t npix, nbytes;
	uint32_t *raw;
	uint8_t *wire;
	int y;

	int npseudo = (c->cur_pending ? 1 : 0) + (c->pt_pending ? 1 : 0);

	if (w <= 0 || h <= 0 || !s->fb) {
		smolrfb_client_reset_damage(c);
		if (npseudo) {
			smolrfb_out_u8(c, 0);
			smolrfb_out_u8(c, 0);
			smolrfb_out_u16(c, (uint16_t) npseudo);
			smolrfb_send_pseudo(s, c);
			c->req_pending = 0;
		}
		return;
	}

	/* Gather the rectangle; fb rows are s->w apart, the wire wants w */
	npix = (size_t) w * h;
	nbytes = npix * bytes;
	raw = malloc(npix * 4);
	if (!raw) {
		smolrfb_client_reset_damage(c);
		return;
	}

	for (y = 0; y < h; y++)
		memcpy(raw + (size_t) y * w,
		       s->fb + (size_t) (y0 + y) * s->w + x0,
		       (size_t) w * 4);

	/* Native is the common case and needs no second buffer */
	if (c->pf_native) {
		wire = (uint8_t *) raw;
	} else {
		wire = malloc(nbytes);
		if (!wire) {
			free(raw);
			smolrfb_client_reset_damage(c);
			return;
		}
		smolrfb_pack_pixels(c, raw, npix, wire);
	}

	smolrfb_out_u8(c, 0);			/* FramebufferUpdate */
	smolrfb_out_u8(c, 0);			/* padding */
	smolrfb_out_u16(c, (uint16_t) (1 + npseudo));
	smolrfb_send_pseudo(s, c);
	smolrfb_out_u16(c, (uint16_t) x0);
	smolrfb_out_u16(c, (uint16_t) y0);
	smolrfb_out_u16(c, (uint16_t) w);
	smolrfb_out_u16(c, (uint16_t) h);
	smolrfb_out_u32(c, SMOLRFB_ENC_RAW);
	smolrfb_out_put(c, wire, nbytes);

	if (wire != (uint8_t *) raw)
		free(wire);
	free(raw);

	smolrfb_client_reset_damage(c);
	c->req_pending = 0;
}

/* Returns bytes consumed, 0 if the message is incomplete. */
static inline size_t smolrfb_handle_message(struct smolrfb *s,
					    struct smolrfb_client *c,
					    const uint8_t *p, size_t n)
{
	switch (p[0]) {
	case SMOLRFB_MSG_SET_PIXEL_FORMAT:
		if (n < 20)
			return 0;
		/* Palette formats need a colour map we do not have */
		if (!p[7]) {
			fprintf(stderr, "smolrfb: client wants a palette format "
				"(%u bpp), only true colour works here\n", p[4]);
			c->st = SMOLRFB_C_DEAD;
			return 20;
		}
		if (p[4] != 8 && p[4] != 16 && p[4] != 32) {
			fprintf(stderr, "smolrfb: client wants %u bpp, only 8, "
				"16 and 32 work here\n", p[4]);
			c->st = SMOLRFB_C_DEAD;
			return 20;
		}
		c->pf_bpp = p[4];
		c->pf_depth = p[5];
		c->pf_big = p[6];
		c->pf_true = p[7];
		c->pf_rmax = smolrfb_get16(p + 8);
		c->pf_gmax = smolrfb_get16(p + 10);
		c->pf_bmax = smolrfb_get16(p + 12);
		c->pf_rsh = p[14];
		c->pf_gsh = p[15];
		c->pf_bsh = p[16];
		c->pf_native = (c->pf_bpp == 32 && c->pf_big == 0 &&
				c->pf_rmax == 255 && c->pf_gmax == 255 &&
				c->pf_bmax == 255 && c->pf_rsh == 16 &&
				c->pf_gsh == 8 && c->pf_bsh == 0);
		fprintf(stderr, "smolrfb: client wants %u bpp, depth %u, %s, "
			"max %u/%u/%u shift %u/%u/%u%s\n",
			c->pf_bpp, c->pf_depth,
			c->pf_big ? "big-endian" : "little-endian",
			c->pf_rmax, c->pf_gmax, c->pf_bmax,
			c->pf_rsh, c->pf_gsh, c->pf_bsh,
			c->pf_native ? " (ours)" : " -- converting");
		/* Everything the client has is now in the wrong format */
		smolrfb_client_reset_damage(c);
		smolrfb_client_damage(c, 0, 0, s->w, s->h);
		return 20;

	case SMOLRFB_MSG_SET_ENCODINGS: {
		unsigned int cnt, i;
		int audio = 0;
		size_t need;

		if (n < 4)
			return 0;
		cnt = smolrfb_get16(p + 2);
		need = 4 + (size_t) cnt * 4;
		if (n < need)
			return 0;
		/*
		 * Raw is all we send and clients must take it, so the only
		 * entry that changes anything is QEMU audio.
		 */
		c->ds_offered = 0;
		c->cur_offered = 0;
		c->pt_offered = 0;
		for (i = 0; i < cnt; i++) {
			if (smolrfb_get32(p + 4 + 4 * i) == SMOLRFB_ENC_QEMU_AUDIO)
				audio = 1;
			if (smolrfb_get32(p + 4 + 4 * i) == SMOLRFB_ENC_DESKTOP_SIZE)
				c->ds_offered = 1;
			if (smolrfb_get32(p + 4 + 4 * i) == SMOLRFB_ENC_RICH_CURSOR)
				c->cur_offered = 1;
			if (smolrfb_get32(p + 4 + 4 * i) == SMOLRFB_ENC_POINTER_TYPE)
				c->pt_offered = 1;
		}
		c->cur_pending = c->cur_offered && s->hide_cursor;
		c->pt_pending = c->pt_offered;
		c->pt_rel = 0;
		c->au_offered = (uint8_t) audio;
		if (!audio) {
			/* It can no longer parse what we would send */
			c->au_on = 0;
			c->au_begun = 0;
			return need;
		}
		/* The ack, as QEMU sends it: one empty rectangle of -259 */
		smolrfb_out_u8(c, 0);
		smolrfb_out_u8(c, 0);
		smolrfb_out_u16(c, 1);
		smolrfb_out_u16(c, 0);
		smolrfb_out_u16(c, 0);
		smolrfb_out_u16(c, (uint16_t) s->w);
		smolrfb_out_u16(c, (uint16_t) s->h);
		smolrfb_out_u32(c, SMOLRFB_ENC_QEMU_AUDIO);
		return need;
	}

	case SMOLRFB_MSG_FB_UPDATE_REQ: {
		int inc, x, y, w, h;

		if (n < 10)
			return 0;
		inc = p[1];
		x = smolrfb_get16(p + 2);
		y = smolrfb_get16(p + 4);
		w = smolrfb_get16(p + 6);
		h = smolrfb_get16(p + 8);
		/* Non-incremental means the client has nothing at all */
		if (!inc)
			smolrfb_client_damage(c, x, y, x + w, y + h);
		c->req_pending = 1;
		c->req_incremental = inc;
		return 10;
	}

	case SMOLRFB_MSG_KEY:
		if (n < 8)
			return 0;
		if (s->input.key)
			s->input.key(s->input.user, smolrfb_get32(p + 4),
				     p[1] != 0);
		return 8;

	case SMOLRFB_MSG_POINTER:
		if (n < 6)
			return 0;
		if (s->input.pointer_c)
			s->input.pointer_c(s->input.user, (int)(c - s->cl),
					   smolrfb_get16(p + 2),
					   smolrfb_get16(p + 4), p[1]);
		else if (s->input.pointer)
			s->input.pointer(s->input.user, smolrfb_get16(p + 2),
					 smolrfb_get16(p + 4), p[1]);
		return 6;

	case SMOLRFB_MSG_CUT_TEXT: {
		uint32_t len;
		size_t have;

		if (n < 8)
			return 0;
		len = smolrfb_get32(p + 4);
		/* Take the header, drop the body as it arrives; see `drop` */
		have = n - 8 < len ? n - 8 : len;
		c->drop = len - (uint32_t) have;
		return 8 + have;
	}

	case SMOLRFB_MSG_QEMU:
		if (n < 2)
			return 0;
		if (p[1] != SMOLRFB_QEMU_AUDIO) {
			smolrfb_die(c, "unknown QEMU client submessage");
			return 0;
		}
		/* QEMU drops the client too: it cannot know the length */
		if (!c->au_offered) {
			smolrfb_die(c, "QEMU audio message without the encoding");
			return 0;
		}
		if (n < 4)
			return 0;
		switch (smolrfb_get16(p + 2)) {
		case SMOLRFB_QAUD_ENABLE:
			if (!c->au_on) {
				c->au_on = 1;
				c->au_gen = ++s->au_gen;
				c->au_rate = 0;
				c->au_prev[0] = c->au_prev[1] = 0;
				fprintf(stderr, "smolrfb: client enabled audio, "
					"format %u, %u channels, %u Hz\n",
					c->au_fmt, c->au_ch,
					(unsigned int) c->au_freq);
			}
			return 4;
		case SMOLRFB_QAUD_DISABLE:
			/* QEMU says nothing back; the client stops by itself */
			c->au_on = 0;
			c->au_begun = 0;
			return 4;
		case SMOLRFB_QAUD_SET_FORMAT: {
			uint32_t freq;

			if (n < 10)
				return 0;
			freq = smolrfb_get32(p + 6);
			if (p[4] > SMOLRFB_AUDIO_S32) {
				smolrfb_die(c, "unknown QEMU audio format");
				return 0;
			}
			if (p[5] != 1 && p[5] != 2) {
				smolrfb_die(c, "QEMU audio wants neither 1 nor 2 channels");
				return 0;
			}
			if (!freq || freq > SMOLRFB_AUDIO_MAX_FREQ) {
				smolrfb_die(c, "QEMU audio rate out of range");
				return 0;
			}
			c->au_fmt = p[4];
			c->au_ch = p[5];
			c->au_freq = freq;
			c->au_rate = 0;
			return 10;
		}
		default:
			smolrfb_die(c, "unknown QEMU audio message");
			return 0;
		}

	default: {
		/* No length to skip past, so the stream is lost */
		static char msg[72];

		snprintf(msg, sizeof(msg),
			 "unknown client message type %u", p[0]);
		smolrfb_die(c, msg);
		return 0;
	}
	}
}

static inline void smolrfb_client_read(struct smolrfb *s,
				       struct smolrfb_client *c)
{
	ssize_t r;

	r = read(c->fd, c->in + c->in_n, sizeof(c->in) - c->in_n);
	if (r == 0) {
		smolrfb_die(c, "client closed the connection");
		return;
	}
	if (r < 0) {
		if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)
			smolrfb_die(c, strerror(errno));
		return;
	}
	c->in_n += (size_t) r;

	for (;;) {
		size_t used;

		if (c->st == SMOLRFB_C_VERSION) {
			if (c->in_n < 12)
				return;
			/* "RFB 003.00X\n" */
			c->rfb_minor = c->in[10] - '0';
			if (c->rfb_minor < 3)
				c->rfb_minor = 3;
			if (c->rfb_minor >= 7) {
				smolrfb_out_u8(c, 1);	/* one security type */
				smolrfb_out_u8(c, 1);	/* None */
			} else {
				smolrfb_out_u32(c, 1);	/* 3.3: server picks; None */
			}
			memmove(c->in, c->in + 12, c->in_n - 12);
			c->in_n -= 12;
			c->st = c->rfb_minor >= 7 ? SMOLRFB_C_SECURITY : SMOLRFB_C_INIT;
			continue;
		}
		if (c->st == SMOLRFB_C_SECURITY) {
			if (c->in_n < 1)
				return;
			if (c->in[0] != 1) {
				smolrfb_die(c, "client chose a security type we did not offer");
				return;
			}
			memmove(c->in, c->in + 1, --c->in_n);
			/* SecurityResult, 3.8 only */
			if (c->rfb_minor >= 8)
				smolrfb_out_u32(c, 0);
			c->st = SMOLRFB_C_INIT;
			continue;
		}
		if (c->st == SMOLRFB_C_INIT) {
			size_t nl;

			if (c->in_n < 1)
				return;		/* ClientInit: shared flag */
			memmove(c->in, c->in + 1, --c->in_n);
			smolrfb_out_u16(c, (uint16_t) s->w);
			smolrfb_out_u16(c, (uint16_t) s->h);
			smolrfb_put_pixel_format(c);
			nl = strlen(s->name);
			smolrfb_out_u32(c, (uint32_t) nl);
			smolrfb_out_put(c, s->name, nl);
			c->st = SMOLRFB_C_READY;
			fprintf(stderr, "smolrfb: client ready, RFB 3.%d, %dx%d\n",
				c->rfb_minor, s->w, s->h);
			/* Nothing sent yet, so it is all dirty */
			smolrfb_client_reset_damage(c);
			smolrfb_client_damage(c, 0, 0, s->w, s->h);
			continue;
		}
		/* SMOLRFB_C_READY */
		if (c->in_n == 0)
			return;
		if (c->drop) {		/* still swallowing a long clipboard */
			size_t k = c->drop < c->in_n ? c->drop : c->in_n;

			c->drop -= (uint32_t) k;
			memmove(c->in, c->in + k, c->in_n - k);
			c->in_n -= k;
			continue;
		}
		used = smolrfb_handle_message(s, c, c->in, c->in_n);
		if (c->st == SMOLRFB_C_DEAD)
			return;
		if (used == 0)
			return;		/* incomplete, wait for more */
		memmove(c->in, c->in + used, c->in_n - used);
		c->in_n -= used;
	}
}

static inline void smolrfb_client_write(struct smolrfb_client *c)
{
	while (c->out_n) {
		ssize_t w = write(c->fd, c->out, c->out_n);

		if (w < 0) {
			if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)
				c->st = SMOLRFB_C_DEAD;
			return;
		}
		memmove(c->out, c->out + w, c->out_n - (size_t) w);
		c->out_n -= (size_t) w;
	}
}

/* A dotted quad to a network order address, what inet_addr() did */
static inline int smolrfb_parse_addr(const char *str, uint32_t *addr)
{
	uint32_t a = 0;
	int octet, val, digits;

	for (octet = 0; octet < 4; octet++) {
		val = 0;
		digits = 0;
		while (*str >= '0' && *str <= '9') {
			val = val * 10 + (*str++ - '0');
			if (val > 255)
				return -EINVAL;
			digits++;
		}
		if (!digits)
			return -EINVAL;
		a = (a << 8) | (uint32_t) val;
		if (octet < 3 && *str++ != '.')
			return -EINVAL;
	}
	if (*str)
		return -EINVAL;

	*addr = htonl(a);

	return 0;
}

static inline int smolrfb_open(struct smolrfb *s, const char *bind_addr,
			       int port, int w, int h, const char *name,
			       const struct smolrfb_input *input)
{
	struct sockaddr_in a = { 0 };
	int one = 1;
	int ret;
	int i;

	if (w <= 0 || h <= 0 || w > SMOLRFB_MAX_DIM || h > SMOLRFB_MAX_DIM)
		return -EINVAL;

	memset(s, 0, sizeof(*s));
	s->w = w;
	s->h = h;
	snprintf(s->name, sizeof(s->name), "%s", name ? name : "smolrfb");
	if (input)
		s->input = *input;
	for (i = 0; i < SMOLRFB_MAX_CLIENTS; i++) {
		s->cl[i].fd = -1;
		s->cl[i].st = SMOLRFB_C_DEAD;
	}

	a.sin_family = AF_INET;
	a.sin_port = htons((uint16_t) port);
	/* Loopback by default, there is no authentication in here */
	if (bind_addr) {
		ret = smolrfb_parse_addr(bind_addr, &a.sin_addr.s_addr);
		if (ret)
			return ret;
	} else {
		a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	}

	s->listen_fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
	if (s->listen_fd < 0)
		return -errno;

	setsockopt(s->listen_fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

	if (bind(s->listen_fd, (struct sockaddr *) &a, sizeof(a)) < 0 ||
	    listen(s->listen_fd, 4) < 0) {
		ret = -errno;
		close(s->listen_fd);
		s->listen_fd = -1;
		return ret;
	}

	return 0;
}

/*
 * The pixels: w*h of them, 32 bits each, 0x00RRGGBB in host order,
 * borrowed and not copied, so keep it alive and keep writing into it.
 * Call this before the first poll. NULL parks the server; clients still
 * connect and see the last thing sent.
 */
static inline void smolrfb_framebuffer(struct smolrfb *s, const uint32_t *fb)
{
	s->fb = fb;
}

/* Overlapping calls are fine, they coalesce into one box per client */
/*
 * A new framebuffer size (and buffer, rows w apart). Only if every client
 * that is connected listed DesktopSize -- one that did not would read the
 * new picture at the old stride -- so it returns -1 and changes nothing
 * otherwise; the caller keeps the old size and may try again later. A
 * client connecting afterwards just gets the new size in ServerInit.
 */
static inline int smolrfb_resize(struct smolrfb *s, int w, int h, const uint32_t *fb)
{
	int i;

	for (i = 0; i < SMOLRFB_MAX_CLIENTS; i++)
		if (s->cl[i].st == SMOLRFB_C_READY && !s->cl[i].ds_offered)
			return -1;
	s->w = w;
	s->h = h;
	s->fb = fb;
	for (i = 0; i < SMOLRFB_MAX_CLIENTS; i++)
		if (s->cl[i].st == SMOLRFB_C_READY) {
			s->cl[i].ds_pending = 1;
			smolrfb_client_reset_damage(&s->cl[i]);
		}
	return 0;
}

static inline void smolrfb_damage(struct smolrfb *s, int x, int y, int w, int h)
{
	int i;

	if (w <= 0 || h <= 0)
		return;

	for (i = 0; i < SMOLRFB_MAX_CLIENTS; i++)
		if (s->cl[i].st == SMOLRFB_C_READY)
			smolrfb_client_damage(&s->cl[i], x, y, x + w, y + h);
}

/* Hide every viewer's own cursor (those that listed Cursor), or show it
   again (they get it back on their next SetEncodings: a transparent
   cursor cannot be withdrawn, so turning it off only stops new ones). */
static inline void smolrfb_hide_cursor(struct smolrfb *s, int on)
{
	int i;

	s->hide_cursor = on;
	for (i = 0; i < SMOLRFB_MAX_CLIENTS; i++)
		if (s->cl[i].st == SMOLRFB_C_READY && s->cl[i].cur_offered && on)
			s->cl[i].cur_pending = 1;
}

/* Ask the viewers that listed QEMU's pointer type change for relative
   motion (on) or absolute positions (off). */
static inline void smolrfb_pointer_relative(struct smolrfb *s, int on)
{
	int i;

	s->want_rel = on;
	for (i = 0; i < SMOLRFB_MAX_CLIENTS; i++)
		if (s->cl[i].st == SMOLRFB_C_READY && s->cl[i].pt_offered)
			s->cl[i].pt_pending = 1;
}

/* Is client k sending relative motion (0x7FFF-centred) now? */
static inline int smolrfb_client_relative(const struct smolrfb *s, int k)
{
	return k >= 0 && k < SMOLRFB_MAX_CLIENTS && s->cl[k].pt_rel;
}

static inline void smolrfb_damage_all(struct smolrfb *s)
{
	smolrfb_damage(s, 0, 0, s->w, s->h);
}

/*
 * ---- sound -------------------------------------------------------------
 *
 * What the clients want: the number with audio enabled, and in *fmt,
 * *channels and *freq what the FIRST enabled of them asked for (any
 * pointer may be NULL). Make the stream at that *freq; a client that
 * asked for another rate still gets one, converted crudely here. The
 * first rather than the latest, so that a second viewer joining or
 * leaving never disturbs the first. Zero clients: nobody to make sound
 * for.
 */
static inline int smolrfb_audio_clients(const struct smolrfb *s,
					int *fmt, int *channels,
					uint32_t *freq)
{
	const struct smolrfb_client *best = NULL;
	int i, n = 0;

	for (i = 0; i < SMOLRFB_MAX_CLIENTS; i++) {
		const struct smolrfb_client *c = &s->cl[i];

		if (c->st != SMOLRFB_C_READY || !c->au_on)
			continue;
		n++;
		if (!best || (int32_t) (c->au_gen - best->au_gen) < 0)
			best = c;
	}
	if (best) {
		if (fmt)
			*fmt = best->au_fmt;
		if (channels)
			*channels = best->au_ch;
		if (freq)
			*freq = best->au_freq;
	}

	return n;
}

/* One frame in the client's format; returns the bytes written */
static inline size_t smolrfb_audio_pack(const struct smolrfb_client *c,
					int l, int r, uint8_t *d)
{
	int v[2] = { l, r };
	size_t k = 0;
	int ch;

	/* Mono is the mean, not the left */
	if (c->au_ch == 1)
		v[0] = (l + r) >> 1;

	for (ch = 0; ch < c->au_ch; ch++) {
		uint16_t u = (uint16_t) (int16_t) v[ch];

		switch (c->au_fmt) {
		case SMOLRFB_AUDIO_U8:
			d[k++] = (uint8_t) ((u >> 8) ^ 0x80);
			break;
		case SMOLRFB_AUDIO_S8:
			d[k++] = (uint8_t) (u >> 8);
			break;
		case SMOLRFB_AUDIO_U16:
			u ^= 0x8000;
			/* fall through */
		case SMOLRFB_AUDIO_S16:
			d[k++] = (uint8_t) u;
			d[k++] = (uint8_t) (u >> 8);
			break;
		case SMOLRFB_AUDIO_U32:
			u ^= 0x8000;
			/* fall through */
		case SMOLRFB_AUDIO_S32:
			/* 16 bits in the top half; the low half is silence */
			d[k++] = 0;
			d[k++] = 0;
			d[k++] = (uint8_t) u;
			d[k++] = (uint8_t) (u >> 8);
			break;
		}
	}

	return k;
}

static inline void smolrfb_audio_msg(struct smolrfb_client *c, uint16_t op)
{
	smolrfb_out_u8(c, SMOLRFB_MSG_QEMU);
	smolrfb_out_u8(c, SMOLRFB_QEMU_AUDIO);
	smolrfb_out_u16(c, op);
}

/*
 * Hand n frames of interleaved stereo S16 at `rate` Hz to every client
 * that enabled audio, converted to the format each asked for. The first
 * data after silence is preceded by begin. Sent straight away rather
 * than at the next poll, because every millisecond here is latency.
 *
 * Make `rate` what smolrfb_audio_clients() says. A client that wants
 * another rate gets a linear conversion, which is enough to keep a
 * second viewer working and no better: it neither filters nor tracks a
 * clock.
 *
 * Like QEMU, data for a client already a second or a whole frame
 * behind is dropped (and counted in au_dropped) instead of queued
 * without limit; a client that far behind is not hearing it anyway.
 */
static inline void smolrfb_audio_push(struct smolrfb *s, const int16_t *lr,
				      size_t n, uint32_t rate)
{
	int i;

	if (!n || !rate)
		return;

	for (i = 0; i < SMOLRFB_MAX_CLIENTS; i++) {
		struct smolrfb_client *c = &s->cl[i];
		size_t fbytes = (size_t) c->au_ch *
			(c->au_fmt <= SMOLRFB_AUDIO_S8 ? 1 :
			 c->au_fmt <= SMOLRFB_AUDIO_S16 ? 2 : 4);
		size_t limit = (size_t) s->w * s->h * 4 + c->au_freq * fbytes;
		size_t nout, k, len;
		uint8_t *buf;
		int native;

		if (c->st != SMOLRFB_C_READY || !c->au_on)
			continue;

		if (limit < (1 << 20))
			limit = 1 << 20;
		if (c->out_n >= limit) {
			c->au_dropped++;
			continue;
		}

		/* At most this many out of a conversion, plus one for luck */
		/*
		 * au_pos is where the client's next frame falls, in 32.32
		 * stream frames counted from au_prev -- the last stream frame
		 * of the previous push -- so lr[0] is 1.0.
		 *
		 * When the stream's rate changes, its next frame comes one OLD
		 * stream frame after au_prev. For a client that was being fed
		 * as it was, that is exactly the client's next frame: 1.0. For
		 * one that was being converted, keep the same moment in the
		 * new units, which is right to within the difference of the
		 * two periods.
		 */
		if (c->au_rate != rate) {
			if (!c->au_rate || c->au_rate == c->au_freq)
				c->au_pos = 1ull << 32;
			else
				c->au_pos = c->au_pos / c->au_rate * rate;
			c->au_rate = rate;
		}

		/* Fed as it is, if the rates agree and no fraction is left over */
		native = c->au_freq == rate && c->au_pos == 1ull << 32;
		nout = native ? n : (size_t) ((uint64_t) n * c->au_freq / rate) + 2;
		buf = malloc(nout * fbytes);
		if (!buf)
			continue;

		len = 0;
		if (native) {
			for (k = 0; k < n; k++)
				len += smolrfb_audio_pack(c, lr[2 * k],
							  lr[2 * k + 1],
							  buf + len);
		} else {
			uint64_t step = ((uint64_t) rate << 32) / c->au_freq;

			for (;;) {
				size_t j = (size_t) (c->au_pos >> 32);
				int64_t f = (int64_t) (c->au_pos & 0xffffffffu);
				/* between frame j and j + 1; frame 0 is au_prev */
				const int16_t *a = j ? lr + 2 * (j - 1) : c->au_prev;
				const int16_t *b = j < n ? lr + 2 * j : a;
				int l, r;

				/* past lr[n - 1], or between it and next time's */
				if (j > n || (j == n && f) || len + fbytes > nout * fbytes)
					break;
				l = (int) (a[0] + (((b[0] - a[0]) * f) >> 32));
				r = (int) (a[1] + (((b[1] - a[1]) * f) >> 32));
				len += smolrfb_audio_pack(c, l, r, buf + len);
				c->au_pos += step;
			}
			c->au_pos -= (uint64_t) n << 32;
		}
		c->au_prev[0] = lr[2 * (n - 1)];
		c->au_prev[1] = lr[2 * (n - 1) + 1];

		if (!c->au_begun) {
			smolrfb_audio_msg(c, SMOLRFB_QAUD_BEGIN);
			c->au_begun = 1;
		}
		if (len) {
			smolrfb_audio_msg(c, SMOLRFB_QAUD_DATA);
			smolrfb_out_u32(c, (uint32_t) len);
			smolrfb_out_put(c, buf, len);
		}
		free(buf);
		if (c->st != SMOLRFB_C_DEAD)
			smolrfb_client_write(c);
	}
}

/*
 * The sound has stopped: end to every client that was sent begin. The
 * next push begins again. Silence that is still a stream -- an Amiga
 * whose channels are idle -- should go on being pushed as zeros instead,
 * so that the viewer's buffering does not restart with every pause.
 */
static inline void smolrfb_audio_stop(struct smolrfb *s)
{
	int i;

	for (i = 0; i < SMOLRFB_MAX_CLIENTS; i++) {
		struct smolrfb_client *c = &s->cl[i];

		if (c->st != SMOLRFB_C_READY || !c->au_begun)
			continue;
		smolrfb_audio_msg(c, SMOLRFB_QAUD_END);
		c->au_begun = 0;
		if (c->st != SMOLRFB_C_DEAD)
			smolrfb_client_write(c);
	}
}

/* Cheap, so use it to skip rendering when nobody is looking */
static inline int smolrfb_clients(const struct smolrfb *s)
{
	return s->nclients;
}

static inline void smolrfb_accept(struct smolrfb *s)
{
	for (;;) {
		struct smolrfb_client *c;
		int one = 1;
		int slot = -1;
		int fd;
		int i;

		fd = accept4(s->listen_fd, NULL, NULL, SOCK_NONBLOCK);
		if (fd < 0)
			break;

		for (i = 0; i < SMOLRFB_MAX_CLIENTS; i++) {
			if (s->cl[i].st == SMOLRFB_C_DEAD && s->cl[i].fd < 0) {
				slot = i;
				break;
			}
		}
		if (slot < 0) {
			fprintf(stderr, "smolrfb: refused a client -- all %d "
				"slots are in use\n", SMOLRFB_MAX_CLIENTS);
			close(fd);
			continue;
		}

		setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));

		c = &s->cl[slot];
		memset(c, 0, sizeof(*c));
		c->fd = fd;
		c->st = SMOLRFB_C_VERSION;
		smolrfb_pf_set_native(c);
		/* QEMU's defaults, for a client that enables without asking */
		c->au_fmt = SMOLRFB_AUDIO_S16;
		c->au_ch = 2;
		c->au_freq = 44100;
		fprintf(stderr, "smolrfb: client %d connected\n", slot);
		smolrfb_client_reset_damage(c);
		/* Offer 3.8; a 3.3 client answers 3.3 and we follow it */
		smolrfb_out_put(c, "RFB 003.008\n", 12);
	}
}

/*
 * Accept, read, update and write. Blocks for up to timeout_ms, -1 for
 * forever, 0 to just poll. Returns the number of connected clients, or
 * -errno on a fatal error.
 */
static inline int smolrfb_poll(struct smolrfb *s, int timeout_ms)
{
	struct pollfd pf[SMOLRFB_MAX_CLIENTS + 1];
	int map[SMOLRFB_MAX_CLIENTS + 1];
	int n = 0;
	int r, i, k;

	pf[n].fd = s->listen_fd;
	pf[n].events = POLLIN;
	pf[n].revents = 0;
	map[n] = -1;
	n++;

	for (i = 0; i < SMOLRFB_MAX_CLIENTS; i++) {
		struct smolrfb_client *c = &s->cl[i];

		if (c->st == SMOLRFB_C_DEAD || c->fd < 0)
			continue;
		pf[n].fd = c->fd;
		pf[n].events = POLLIN;
		/* Asking for POLLOUT with nothing to write spins */
		if (c->out_n)
			pf[n].events |= POLLOUT;
		pf[n].revents = 0;
		map[n] = i;
		n++;
	}

	r = poll(pf, n, timeout_ms);
	if (r < 0 && errno != EINTR)
		return -errno;

	if (r > 0 && (pf[0].revents & POLLIN))
		smolrfb_accept(s);

	for (k = 1; k < n; k++) {
		struct smolrfb_client *c = &s->cl[map[k]];

		if (c->st == SMOLRFB_C_DEAD)
			continue;
		if (pf[k].revents & (POLLIN | POLLHUP | POLLERR))
			smolrfb_client_read(s, c);
		if (c->st != SMOLRFB_C_DEAD && (pf[k].revents & POLLOUT))
			smolrfb_client_write(c);
	}

	/* After the reads, so a request from this round is answered now */
	for (i = 0; i < SMOLRFB_MAX_CLIENTS; i++) {
		struct smolrfb_client *c = &s->cl[i];

		if (c->st != SMOLRFB_C_READY || !c->req_pending)
			continue;
		if (c->ds_pending) {
			/* the new size first, as the answer to this request; the
			   picture follows the client's next one */
			smolrfb_out_u8(c, 0);
			smolrfb_out_u8(c, 0);
			smolrfb_out_u16(c, 1);
			smolrfb_out_u16(c, 0);
			smolrfb_out_u16(c, 0);
			smolrfb_out_u16(c, (uint16_t) s->w);
			smolrfb_out_u16(c, (uint16_t) s->h);
			smolrfb_out_u32(c, SMOLRFB_ENC_DESKTOP_SIZE);
			c->ds_pending = 0;
			c->req_pending = 0;
			smolrfb_client_damage(c, 0, 0, s->w, s->h);
			smolrfb_client_write(c);
			continue;
		}
		if (!smolrfb_client_has_damage(c) && !c->cur_pending && !c->pt_pending)
			continue;	/* incremental with nothing new: stay silent */
		smolrfb_send_update(s, c);
		if (c->st != SMOLRFB_C_DEAD)
			smolrfb_client_write(c);
	}

	s->nclients = 0;
	for (i = 0; i < SMOLRFB_MAX_CLIENTS; i++) {
		struct smolrfb_client *c = &s->cl[i];

		if (c->st == SMOLRFB_C_DEAD && c->fd >= 0)
			smolrfb_client_kill(c);
		else if (c->st != SMOLRFB_C_DEAD)
			s->nclients++;
	}

	return s->nclients;
}

static inline void smolrfb_close(struct smolrfb *s)
{
	int i;

	/* A zeroed, never opened struct: fd 0 is stdin, not ours */
	if (s->listen_fd <= 0)
		return;

	for (i = 0; i < SMOLRFB_MAX_CLIENTS; i++)
		if (s->cl[i].fd >= 0)
			smolrfb_client_kill(&s->cl[i]);

	close(s->listen_fd);
	s->listen_fd = -1;
}

#define __smolrfb_cleanup __attribute__((cleanup(smolrfb_close)))

#endif /* _SMOLRFB_H */
