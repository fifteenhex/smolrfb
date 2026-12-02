// SPDX-License-Identifier: GPL-3.0-or-later

/*
 * smolrfb_audiotb - a pretend card making sound, served over VNC.
 *
 *	smolrfb_audiotb <port> <seconds> <ppm> <jitter_ms> <tone|bursts|gap|stall|drop>
 *
 * The whole host path with only the card replaced: a source running at
 * the A4000's audio rate times (1 + ppm/1e6) posts frames into a ring laid
 * out exactly as A4000-AUDIO.md specifies (8-byte words, L, R and the
 * frame's own sequence number), the host loop reads that ring the way the
 * A4000 tool would, feeds smolrfb_apipe and serves through smolrfb. The
 * loop sleeps a random 0..jitter_ms each round and now and then stalls
 * for twice that, which is the scheduling a busy host gives it.
 *
 * Signals, defined on the CARD's clock:
 *   tone    left a triangle sweep 50 Hz..12 kHz..50 Hz every 20 s,
 *           right a steady 997 Hz; both at half scale
 *   bursts  100 ms of 1 kHz every 500 ms (2 ms raised-cosine edges);
 *           prints "marker <frame> <ns>" for each burst's first frame,
 *           ns being CLOCK_MONOTONIC when the card made it
 *   gap     the tone, but the card stops between 8 s and 9.5 s
 *   stall   the tone, but at 8 s the HOST stops for 300 ms, five times
 *           the jitter buffer: the backlog has to be skipped, not played
 *   drop    the tone, but the card loses one frame at 5 s, so the
 *           reader's lost-frame rule and smolrfb_apipe_discont() run
 *
 * smolrfb_audioclient.py records what a viewer would get and
 * smolrfb_audiocheck.py says whether it is any good.
 */
#include "smolrfb.h"
#include "smolrfb_audio.h"

#define WIDTH		320
#define HEIGHT		200

/* A4000-AUDIO.md: the chipset clock over 512 */
#define CARD_CLOCK	28358000.0
#define CARD_RATE	(CARD_CLOCK / 512)
#define RING_N		65536		/* frames, a power of two: 1.18 s */
#define CARD_BURST	16		/* frames the card posts at once */
#define LOST_AHEAD	64		/* a frame is lost once this one is here */

static uint32_t framebuffer[WIDTH * HEIGHT];
static uint64_t ring[RING_N];
static struct smolrfb_apipe apipe;

static uint32_t rng = 0x12345678;

static uint32_t xorshift(void)
{
	rng ^= rng << 13;
	rng ^= rng >> 17;
	rng ^= rng << 5;
	return rng;
}

static int16_t s16(double v)
{
	v *= 32767.0;
	return (int16_t) (v < 0 ? v - 0.5 : v + 0.5);
}

/* ---- the card ---------------------------------------------------------- */

static int mode;		/* 0 tone, 1 bursts, 2 gap, 3 stall, 4 drop */
static double sweep_phase;
static uint64_t card_frames;	/* frames posted */

static void card_sample(uint64_t k, int16_t *l, int16_t *r)
{
	double t = (double) k / CARD_RATE;

	if (mode == 1) {
		double tb = t - 0.5 * (double) (int64_t) (t / 0.5);
		double env, v;

		if (tb >= 0.1) {
			*l = *r = 0;
			return;
		}
		env = 1;
		if (tb < 0.002)
			env = 0.5 - 0.5 * smolrfb_sin(SMOLRFB_PI * (tb / 0.002 + 0.5));
		else if (tb > 0.098)
			env = 0.5 - 0.5 * smolrfb_sin(SMOLRFB_PI * ((0.1 - tb) / 0.002 + 0.5));
		v = 0.5 * env * smolrfb_sin(2 * SMOLRFB_PI * 1000.0 * tb);
		*l = *r = s16(v);
		return;
	}

	/* A triangle sweep: the phase advances by the frequency of the moment */
	{
		double c = t / 20.0 - (double) (int64_t) (t / 20.0);
		double f = 50.0 + (12000.0 - 50.0) * (c < 0.5 ? 2 * c : 2 - 2 * c);

		sweep_phase += 2 * SMOLRFB_PI * f / CARD_RATE;
		if (sweep_phase > 2 * SMOLRFB_PI)
			sweep_phase -= 2 * SMOLRFB_PI;
		*l = s16(0.5 * smolrfb_sin(sweep_phase));
		*r = s16(0.5 * smolrfb_sin(2 * SMOLRFB_PI * 997.0 * t));
	}
}

/* Post whatever the card has made by now, a burst at a time */
static void card_run(uint64_t t_ns, double rate)
{
	uint64_t want = (uint64_t) ((double) t_ns * 1e-9 * rate);

	want -= want % CARD_BURST;
	while (card_frames < want) {
		uint64_t k = card_frames;
		int16_t l, r;

		card_sample(k, &l, &r);
		/* drop mode: the card loses one frame, five seconds in */
		if (!(mode == 4 && k == (uint64_t) (5 * CARD_RATE)))
			ring[k & (RING_N - 1)] = (uint64_t) (uint16_t) l |
						 ((uint64_t) (uint16_t) r << 16) |
						 ((uint64_t) (uint32_t) k << 32);
		card_frames++;
	}
}

/* ---- the host's reader: A4000-AUDIO.md, "reading the ring" ------------- */

static uint64_t rd;		/* next frame to read, absolute */
static uint32_t resyncs;

static void host_read(void)
{
	static int16_t buf[2 * 1024];
	size_t n = 0;

	for (;;) {
		uint64_t w = ring[rd & (RING_N - 1)];
		uint32_t seq = (uint32_t) (w >> 32);

		if (seq != (uint32_t) rd) {
			uint64_t ahead = ring[(rd + LOST_AHEAD) & (RING_N - 1)];
			int over = (int32_t) (seq - (uint32_t) rd) > 0;
			int lost = (uint32_t) (ahead >> 32) == (uint32_t) (rd + LOST_AHEAD);

			/*
			 * Written over (seq ahead): we fell more than a ring
			 * behind, so go on from the oldest frame still there.
			 * Never written although frames well after it were
			 * (the card lost it): step over it. Otherwise it is
			 * simply not here yet. Either loss is a discontinuity.
			 */
			if (!over && !lost)
				break;
			if (n)
				smolrfb_apipe_in(&apipe, buf, n);
			n = 0;
			smolrfb_apipe_discont(&apipe);
			rd += over ? (uint32_t) (seq - (uint32_t) rd) : 1;
			resyncs++;
			continue;
		}
		buf[2 * n] = (int16_t) (uint16_t) w;
		buf[2 * n + 1] = (int16_t) (uint16_t) (w >> 16);
		rd++;
		if (++n == 1024) {
			smolrfb_apipe_in(&apipe, buf, n);
			n = 0;
		}
	}
	if (n)
		smolrfb_apipe_in(&apipe, buf, n);
}

int main(int argc, char **argv, char **envp)
{
	struct smolrfb __smolrfb_cleanup server = { 0 };
	int port, seconds, jitter;
	double ppm, rate;
	uint64_t t0, now, card_t0, paused = 0, last_stat, last_paint;
	uint32_t stalls = 0;
	int stalled = 0;
	uint64_t marker_next = 0;
	int tick = 0, x, y, ret;

	if (argc < 6) {
		printf("usage: smolrfb_audiotb <port> <seconds> <ppm> <jitter_ms> "
		       "<tone|bursts|gap|stall|drop>\n");
		return 1;
	}
	port = atoi(argv[1]);
	seconds = atoi(argv[2]);
	ppm = atoi(argv[3]);
	jitter = atoi(argv[4]);
	mode = !strcmp(argv[5], "bursts") ? 1 : !strcmp(argv[5], "gap") ? 2 :
	       !strcmp(argv[5], "stall") ? 3 : !strcmp(argv[5], "drop") ? 4 : 0;
	rate = CARD_RATE * (1 + ppm * 1e-6);

	for (y = 0; y < HEIGHT; y++)
		for (x = 0; x < WIDTH; x++)
			framebuffer[y * WIDTH + x] = ((x * 255 / WIDTH) << 16) |
						     ((y * 255 / HEIGHT) << 8) | 0x40;

	ret = smolrfb_open(&server, NULL, port, WIDTH, HEIGHT, "smolrfb audio", NULL);
	if (ret) {
		printf("smolrfb_open() failed: %d\n", ret);
		return 1;
	}
	smolrfb_framebuffer(&server, framebuffer);

	/* Every slot a lap behind, so nothing reads as written */
	for (x = 0; x < RING_N; x++)
		ring[x] = (uint64_t) (uint32_t) (x - RING_N) << 32;

	smolrfb_apipe_init(&apipe, CARD_RATE, 48000, 60);

	printf("listening on 127.0.0.1:%d, card at %d Hz (%d ppm), "
	       "jitter %d ms\n", port, (int) rate, (int) ppm, jitter);

	/* Wait for a listener, so the run covers what it records */
	while (smolrfb_audio_clients(&server, NULL, NULL, NULL) == 0) {
		ret = smolrfb_poll(&server, 10);
		if (ret < 0)
			return 1;
	}

	t0 = last_stat = last_paint = smolrfb_now_ns();
	card_t0 = t0;

	for (;;) {
		uint64_t ct;

		now = smolrfb_now_ns();
		if (now - t0 >= (uint64_t) seconds * 1000000000ull)
			break;

		/* The card: stopped for a second and a half in gap mode */
		if (mode == 2 && now - t0 >= 8000000000ull &&
		    now - t0 < 9500000000ull)
			paused = now - t0 - 8000000000ull;
		ct = now - card_t0 - paused;
		card_run(ct, rate);

		/*
		 * Each burst starts on the first frame at or after a
		 * multiple of half a second of card time; it was made when
		 * the card's (fast or slow) clock got there.
		 */
		while (mode == 1) {
			uint64_t k = (uint64_t) (0.5 * marker_next * CARD_RATE);

			while ((double) k / CARD_RATE < 0.5 * marker_next)
				k++;
			if (k >= card_frames)
				break;
			printf("marker %llu %llu\n", (unsigned long long) k,
			       (unsigned long long) (card_t0 +
				(uint64_t) ((double) k / rate * 1e9)));
			marker_next++;
		}

		host_read();
		smolrfb_apipe_serve(&apipe, &server, now);

		/* Pictures too, so audio shares the socket with updates */
		if (now - last_paint > 20000000ull) {
			int px = (tick++ * 4) % (WIDTH - 16);

			for (y = 0; y < 16; y++)
				for (x = 0; x < 16; x++)
					framebuffer[(20 + y) * WIDTH + px + x] ^= 0x00FF0000;
			smolrfb_damage(&server, px, 20, 16, 16);
			last_paint = now;
		}

		if (now - last_stat >= 1000000000ull) {
			printf("t %d fill_min_ms %d fill_max_ms %d corr_ppm %d "
			       "under %u skip %u over %u stop %u stalls %u\n",
			       (int) ((now - t0) / 1000000000ull),
			       (int) apipe.stat.fill_min_ms,
			       (int) (apipe.stat.fill_max_ms + 0.999),
			       (int) (apipe.corr * 1e6), apipe.stat.underruns,
			       apipe.stat.skips, apipe.stat.overflows,
			       apipe.stat.stops, stalls);
			smolrfb_apipe_stat_reset(&apipe);
			last_stat = now;
		}

		ret = smolrfb_poll(&server, jitter ? (int) (xorshift() % (jitter + 1)) : 1);
		if (ret < 0)
			return 1;
		if (mode == 3 && !stalled && now - t0 >= 8000000000ull) {
			usleep(300000);
			stalled = 1;
		}
		/* Now and then the host is busy elsewhere for a while */
		if (jitter && xorshift() % 200 == 0) {
			usleep(2000 * jitter);
			stalls++;
		}
	}

	printf("summary ppm %d jitter %d corr_ppm %d underruns %u skips %u "
	       "overflows %u stops %u resyncs %u stalls %u in %llu out %llu\n",
	       (int) ppm, jitter, (int) (apipe.corr * 1e6), apipe.stat.underruns,
	       apipe.stat.skips, apipe.stat.overflows, apipe.stat.stops, resyncs,
	       stalls, (unsigned long long) apipe.stat.frames_in,
	       (unsigned long long) apipe.stat.frames_out);

	return 0;
}
