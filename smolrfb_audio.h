// SPDX-License-Identifier: GPL-3.0-or-later

#ifndef _SMOLRFB_AUDIO_H
#define _SMOLRFB_AUDIO_H

/*
 * smolrfb_audio - sound made on somebody else's clock, played on ours.
 *
 * The samples come from a device -- an emulated Amiga on an FPGA card --
 * at a rate fixed by ITS crystal, and they arrive in lumps whenever the
 * host gets round to reading them. They have to leave as a steady stream
 * at the rate the viewer asked for, timed by the host's clock. The two
 * clocks never agree exactly (the A4000's chipset runs at 28.358 MHz, not
 * PAL's 28.37516, so 0.06% before anything else is counted), so a fixed
 * ratio drifts until the buffer between them runs dry or overflows.
 *
 * So: a jitter buffer, and a resampler whose ratio is steered by how full
 * that buffer is. The steering is slow on purpose -- a PI loop on the
 * fill averaged over half a second, settling in tens of seconds and never
 * moving the pitch more than SMOLRFB_APIPE_MAX_PPM -- because a fast loop
 * turns scheduling jitter into audible wobble, while a slow one only has
 * to follow a crystal, which does not move.
 *
 *	struct smolrfb_apipe p;		// big: static or heap, not stack
 *
 *	smolrfb_apipe_init(&p, 55386.7, 48000, 60);
 *	for (;;) {
 *		smolrfb_apipe_in(&p, frames, n);	// whatever arrived
 *		smolrfb_apipe_serve(&p, &rfb, smolrfb_now_ns());
 *		smolrfb_poll(&rfb, 5);
 *	}
 *
 * Interpolation is windowed sinc (Kaiser), cut off below the lower of the
 * two Nyquist rates, so a 55 kHz source goes to 44.1 kHz without folding
 * its top octave down into the audible band.
 *
 * Starting, stopping and gaps: output starts once the buffer reaches its
 * target fill; if it runs dry the last sample is faded to zero (a corner,
 * not a step), silence is sent while it refills, and the sound fades back
 * in. Dry for longer than SMOLRFB_APIPE_STOP_MS and the stream is ended
 * (QEMU audio's "end"), to begin again when samples return. A buffer far
 * over its target -- the host stalled, or nobody was listening -- skips
 * forward with a crossfade instead of playing the backlog late.
 *
 * Floating point but no libm, so it builds under nolibc.
 */

#ifndef SMOLRFB_APIPE_FIFO
#define SMOLRFB_APIPE_FIFO	32768	/* frames, a power of two; 0.59 s at 55 kHz */
#endif
#define SMOLRFB_APIPE_TAPS	48	/* sinc taps, even */
#define SMOLRFB_APIPE_PHASES	128	/* fractional positions in the table */
#define SMOLRFB_APIPE_BETA	7.0	/* Kaiser beta: about 70 dB stopband */
#define SMOLRFB_APIPE_MAX_PPM	5000	/* the loop's pitch authority, 0.5% */
#define SMOLRFB_APIPE_FADE_MS	3
#define SMOLRFB_APIPE_XFADE_MS	10
#define SMOLRFB_APIPE_STOP_MS	250
#define SMOLRFB_APIPE_CHUNK_MS	4	/* smallest data message */

enum smolrfb_apipe_state {
	SMOLRFB_APIPE_STOPPED,	/* nothing going out; waiting for the fill */
	SMOLRFB_APIPE_RUN,
	SMOLRFB_APIPE_DRY,	/* ran out: sending silence while it refills */
};

struct smolrfb_apipe {
	double in_rate;		/* the source's nominal rate */
	uint32_t out_rate;
	double target;		/* fill to start at, in input frames */
	double hold;		/* fill the loop holds: see smolrfb_apipe_steer */
	uint32_t settle;	/* output frames run since the last start */

	/* Input: a ring of stereo frames, indexed by absolute frame count */
	int16_t fifo[SMOLRFB_APIPE_FIFO][2];
	uint64_t wr;		/* frames ever written */
	double pos;		/* absolute input position of the next output */
	uint64_t disc;		/* frames from here on do not follow on; 0 = none */

	float h[SMOLRFB_APIPE_PHASES + 1][SMOLRFB_APIPE_TAPS];

	/* The loop */
	double step0;		/* in_rate / out_rate */
	double fbar;		/* averaged fill, input frames */
	int fbar_init;		/* start the average again from the next sample */
	double integ;		/* integral of the fill error, seconds^2 */
	double corr;		/* the ratio's correction, 1 = +100% */
	double e_last;		/* the last fill error, seconds */
	double snap[2];		/* integ half a second and a second ago */
	uint32_t snap_n;	/* output frames since the last snapshot */

	/* Output pacing on the host clock */
	enum smolrfb_apipe_state st;
	uint64_t t0;		/* ns; out_n frames due since then */
	uint64_t out_n;
	unsigned int ramp;	/* frames into a fade-in, < fade */
	unsigned int fade;	/* fade length, output frames */
	unsigned int dry_n;	/* output frames sent dry */
	unsigned int fo;	/* frames into a fade-out, from 1; 0 = none */
	int16_t last[2];	/* the last frame sent */
	/* A skip in progress: crossfade from pos to pos + skip */
	double skip;
	unsigned int xf, xf_len;

	/* What happened, for whoever is watching */
	struct {
		uint64_t frames_in, frames_out;
		uint32_t underruns;	/* went dry while running */
		uint32_t skips;		/* skipped forward, over target */
		uint32_t overflows;	/* the ring itself filled up */
		uint32_t stops;		/* ends sent */
		double fill_min_ms, fill_max_ms;	/* since last read */
	} stat;
};

/* ---- maths without libm ------------------------------------------------ */

#define SMOLRFB_PI 3.14159265358979323846

static inline double smolrfb_sin(double x)
{
	double x2, t, sum;
	int k;

	/* Into [-pi, pi], then a Taylor series that is plenty there */
	x -= 2 * SMOLRFB_PI * (double) (int64_t) (x / (2 * SMOLRFB_PI));
	if (x > SMOLRFB_PI)
		x -= 2 * SMOLRFB_PI;
	else if (x < -SMOLRFB_PI)
		x += 2 * SMOLRFB_PI;

	x2 = x * x;
	t = x;
	sum = x;
	for (k = 1; k < 12; k++) {
		t *= -x2 / ((2 * k) * (2 * k + 1));
		sum += t;
	}

	return sum;
}

/* The modified Bessel function I0, by its series */
static inline double smolrfb_i0(double x)
{
	double sum = 1, t = 1, q = x * x / 4;
	int k;

	for (k = 1; k < 64 && t > 1e-14 * sum; k++) {
		t *= q / ((double) k * k);
		sum += t;
	}

	return sum;
}

static inline double smolrfb_sqrt(double x)
{
	double r = x > 1 ? x : 1;
	int k;

	if (x <= 0)
		return 0;
	for (k = 0; k < 60; k++)
		r = 0.5 * (r + x / r);

	return r;
}

/* CLOCK_MONOTONIC in nanoseconds */
static inline uint64_t smolrfb_now_ns(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);

	return (uint64_t) ts.tv_sec * 1000000000ull + (uint64_t) ts.tv_nsec;
}

/* ---- the pipe ------------------------------------------------------------ */

/*
 * The table: h[p][k] is the filter for tap k when the output falls p/PHASES
 * of the way from input frame (T/2 - 1) to T/2 of the window. Each phase
 * is normalised to unity gain, so a DC input comes out exactly.
 */
static inline void smolrfb_apipe_table(struct smolrfb_apipe *p)
{
	const int T = SMOLRFB_APIPE_TAPS;
	double fc, i0b = smolrfb_i0(SMOLRFB_APIPE_BETA);
	int ph, k;

	/* Cut-off relative to the input rate: below the lower Nyquist */
	fc = 0.5 * (p->out_rate < p->in_rate ? p->out_rate / p->in_rate : 1.0);
	fc *= 0.90;

	for (ph = 0; ph <= SMOLRFB_APIPE_PHASES; ph++) {
		double frac = (double) ph / SMOLRFB_APIPE_PHASES, sum = 0;
		double v[SMOLRFB_APIPE_TAPS];

		for (k = 0; k < T; k++) {
			/* distance from the output point, in input frames */
			double x = (double) (k - (T / 2 - 1)) - frac;
			double r = x / (T / 2.0), w, s;

			w = r * r < 1 ? smolrfb_i0(SMOLRFB_APIPE_BETA *
						   smolrfb_sqrt(1 - r * r)) / i0b : 0;
			s = x == 0 ? 2 * fc :
				smolrfb_sin(2 * SMOLRFB_PI * fc * x) / (SMOLRFB_PI * x);
			v[k] = w * s;
			sum += v[k];
		}
		for (k = 0; k < T; k++)
			p->h[ph][k] = (float) (v[k] / sum);
	}
}

static inline void smolrfb_apipe_stat_reset(struct smolrfb_apipe *p)
{
	p->stat.fill_min_ms = 1e9;
	p->stat.fill_max_ms = -1e9;
}

/*
 * in_rate: the source's nominal frames per second (its own clock says
 * so; this one only needs to be within SMOLRFB_APIPE_MAX_PPM of the
 * truth). out_rate: what the viewer asked for. target_ms: the jitter
 * buffer, which is most of the latency; it must cover the longest gap
 * between the host's reads of the source.
 */
static inline void smolrfb_apipe_init(struct smolrfb_apipe *p, double in_rate,
				      uint32_t out_rate, unsigned int target_ms)
{
	memset(p, 0, sizeof(*p));
	p->in_rate = in_rate;
	p->out_rate = out_rate;
	p->target = in_rate * target_ms / 1000.0;
	p->step0 = in_rate / out_rate;
	p->fade = out_rate * SMOLRFB_APIPE_FADE_MS / 1000;
	p->xf_len = out_rate * SMOLRFB_APIPE_XFADE_MS / 1000;
	p->st = SMOLRFB_APIPE_STOPPED;
	/* Nothing to interpolate from yet: start on a window of zeros */
	p->wr = SMOLRFB_APIPE_TAPS;
	p->pos = SMOLRFB_APIPE_TAPS / 2;
	smolrfb_apipe_table(p);
	smolrfb_apipe_stat_reset(p);
}

/*
 * A new output rate (another viewer asked): keeps the samples and what
 * the loop has learnt about the source's clock, which is the same clock.
 */
static inline void smolrfb_apipe_set_rate(struct smolrfb_apipe *p,
					  uint32_t out_rate)
{
	if (out_rate == p->out_rate || !out_rate)
		return;
	/*
	 * The schedule carries on from where the old rate had got to:
	 * out_n frames after t0 is a moment on the host clock, and that is
	 * where the new rate's frame 0 falls.
	 */
	p->t0 += p->out_n * 1000000000ull / p->out_rate;
	p->out_n = 0;
	p->out_rate = out_rate;
	p->step0 = p->in_rate / out_rate;
	p->fade = out_rate * SMOLRFB_APIPE_FADE_MS / 1000;
	p->xf_len = out_rate * SMOLRFB_APIPE_XFADE_MS / 1000;
	/* a fade or crossfade under way just finishes at the new length */
	smolrfb_apipe_table(p);
}

static inline double smolrfb_apipe_fill(const struct smolrfb_apipe *p)
{
	return (double) p->wr - p->pos;
}

/*
 * What comes in next does not follow on from what came before: the
 * caller lost samples (fell a whole ring behind its source, say). What is
 * buffered plays out and fades, and the new samples fade in after it,
 * where joining the two would be a step.
 */
static inline void smolrfb_apipe_discont(struct smolrfb_apipe *p)
{
	if (!p->disc)
		p->disc = p->wr;
}

/* The end of what can be played without crossing a discontinuity */
static inline double smolrfb_apipe_end(const struct smolrfb_apipe *p)
{
	return (double) (p->disc ? p->disc : p->wr);
}

/*
 * Stopped or dry: nothing is playing, so a discontinuity costs nothing.
 * Start again on the far side of it, at the newest target's worth.
 */
static inline void smolrfb_apipe_cross(struct smolrfb_apipe *p)
{
	double first;

	if (!p->disc)
		return;
	first = (double) p->disc + SMOLRFB_APIPE_TAPS / 2;
	p->pos = (double) p->wr - p->target;
	if (p->pos < first)
		p->pos = first;
	p->disc = 0;
}

/* Samples from the source: n interleaved stereo frames */
static inline void smolrfb_apipe_in(struct smolrfb_apipe *p, const int16_t *lr,
				    size_t n)
{
	const size_t mask = SMOLRFB_APIPE_FIFO - 1;
	size_t k;

	for (k = 0; k < n; k++) {
		p->fifo[p->wr & mask][0] = lr[2 * k];
		p->fifo[p->wr & mask][1] = lr[2 * k + 1];
		p->wr++;
	}
	p->stat.frames_in += n;

	/*
	 * The ring is full when the window behind pos is being overwritten:
	 * nobody has taken anything out for half a second. Keep the newest.
	 */
	if (smolrfb_apipe_fill(p) > SMOLRFB_APIPE_FIFO - 2 * SMOLRFB_APIPE_TAPS) {
		p->pos = (double) p->wr - p->target;
		p->xf = 0;
		p->skip = 0;
		p->disc = 0;
		p->stat.overflows++;
	}
}

/* One channel of one output frame at input position x */
static inline float smolrfb_apipe_interp(const struct smolrfb_apipe *p,
					 double x, int ch)
{
	const size_t mask = SMOLRFB_APIPE_FIFO - 1;
	int64_t i = (int64_t) x;
	double f = (x - (double) i) * SMOLRFB_APIPE_PHASES;
	int ph = (int) f;
	float a = (float) (f - ph), acc0 = 0, acc1 = 0;
	uint64_t base = (uint64_t) (i - (SMOLRFB_APIPE_TAPS / 2 - 1));
	int k;

	for (k = 0; k < SMOLRFB_APIPE_TAPS; k++) {
		float s = p->fifo[(base + k) & mask][ch];

		acc0 += s * p->h[ph][k];
		acc1 += s * p->h[ph + 1][k];
	}

	return acc0 + (acc1 - acc0) * a;
}

static inline int16_t smolrfb_apipe_clip(float v)
{
	if (v >= 32767.f)
		return 32767;
	if (v <= -32768.f)
		return -32768;
	return (int16_t) (v < 0 ? v - 0.5f : v + 0.5f);
}

/* Raised cosine, 0 at i = 0 to 1 at i = n */
static inline float smolrfb_apipe_ramp(unsigned int i, unsigned int n)
{
	if (i >= n)
		return 1;
	return (float) (0.5 - 0.5 * smolrfb_sin(SMOLRFB_PI * ((double) i / n + 0.5)));
}

/*
 * Can `ahead` more outputs be made from pos (and from pos + skip,
 * mid-crossfade)?
 */
static inline int smolrfb_apipe_have(const struct smolrfb_apipe *p,
				     unsigned int ahead)
{
	double need = p->pos + (p->xf ? p->skip : 0) +
		      (ahead + 1) * p->step0 * (1 + p->corr) +
		      SMOLRFB_APIPE_TAPS / 2 + 1;

	return need <= smolrfb_apipe_end(p);
}

/*
 * The loop, once per batch of n output frames: average the fill, steer.
 *
 * With the correction c, fill changes at in_rate * (drift - c) frames a
 * second, so in seconds e' = drift - c. c = Kp e + Ki integral(e) makes
 * that a second-order loop, s^2 + Kp s + Ki: critically damped for
 * omega 0.1 rad/s, a time constant of ten seconds. The fill is averaged
 * over a second first, which is what keeps lumpy reads out of the
 * pitch: at Kp 0.2, a millisecond of error is 200 ppm, a third of a cent.
 *
 * WHAT IS HELD IS THE FILL THE STREAM STARTED WITH, not the target. The
 * fill is sampled when the caller gets round to it, which is not when
 * the stream started, and what offset that leaves depends on the host;
 * steering it away would bend the pitch for no benefit. So the first second after a start only
 * measures, and what it measured becomes the set point. The same goes
 * after anything that moves the fill on purpose -- a restart after a
 * dry spell, a skip, a discontinuity, a stall -- except that there the
 * error is FROZEN at its last value for the second rather than zeroed,
 * so the correction does not jump and a loop still learning the clock
 * carries on from where it was. The integral carries over likewise: it
 * is the source's clock, which has not changed.
 */
static inline void smolrfb_apipe_steer(struct smolrfb_apipe *p, size_t n,
					double fill)
{
	const double w = 0.3, kp = 2 * w, ki = w * w, tau = 0.5;
	const double max = SMOLRFB_APIPE_MAX_PPM * 1e-6;
	double dt = (double) n / p->out_rate;
	double e, a;

	a = dt / tau;
	if (a > 1 || p->fbar_init)
		a = 1;
	p->fbar_init = 0;
	p->fbar += (fill - p->fbar) * a;

	if (p->settle < p->out_rate) {
		/* Measuring: the error stays what it was, nothing integrates */
		p->settle += (uint32_t) n;
		e = p->e_last;
		p->hold = p->fbar - e * p->in_rate;
	} else {
		e = (p->fbar - p->hold) / p->in_rate;
		p->integ += e * dt;
	}
	p->e_last = e;

	/* Snapshots, for an underrun to roll back to: see smolrfb_apipe_dry */
	p->snap_n += (uint32_t) n;
	if (p->snap_n >= p->out_rate / 2) {
		p->snap_n = 0;
		p->snap[1] = p->snap[0];
		p->snap[0] = p->integ;
	}
	/* No windup past what the correction could use */
	if (ki * p->integ > max)
		p->integ = max / ki;
	if (ki * p->integ < -max)
		p->integ = -max / ki;

	p->corr = kp * e + ki * p->integ;
	if (p->corr > max)
		p->corr = max;
	if (p->corr < -max)
		p->corr = -max;
}

/*
 * Out of samples. If that is because the source stopped, the last
 * stretch before it was not its clock changing: the fill fell as fast as
 * the output took it, and the loop steered hard against that. Forget it
 * -- put the integral back to a snapshot from before the fall and let
 * the restart measure a new set point from nothing. At a discontinuity
 * the samples never stopped and the loop's state is good, so keep it.
 */
static inline void smolrfb_apipe_dry(struct smolrfb_apipe *p)
{
	p->st = SMOLRFB_APIPE_DRY;
	if (!p->disc) {
		p->integ = p->snap[1];
		p->snap[0] = p->snap[1];
		p->e_last = 0;
	}
	p->stat.underruns++;
}

/*
 * Make up to `max` frames (interleaved stereo S16) of what is due by
 * now_ns. Returns how many; 0 is normal between chunks. *stopped is set
 * when the stream has just ended for want of input, which is when the
 * caller should tell its viewers (smolrfb_audio_stop).
 */
static inline size_t smolrfb_apipe_out(struct smolrfb_apipe *p, uint64_t now_ns,
				       int16_t *lr, size_t max, int *stopped)
{
	uint64_t due;
	size_t n, k;
	double fill = smolrfb_apipe_fill(p), fill_ms;

	*stopped = 0;

	fill_ms = fill * 1000.0 / p->in_rate;
	if (p->st != SMOLRFB_APIPE_STOPPED) {
		if (fill_ms < p->stat.fill_min_ms)
			p->stat.fill_min_ms = fill_ms;
		if (fill_ms > p->stat.fill_max_ms)
			p->stat.fill_max_ms = fill_ms;
	}

	if (p->st == SMOLRFB_APIPE_STOPPED) {
		smolrfb_apipe_cross(p);
		fill = smolrfb_apipe_fill(p);
		if (fill < p->target)
			return 0;
		/* Enough to start on: from now, fading in */
		p->st = SMOLRFB_APIPE_RUN;
		p->t0 = now_ns;
		p->out_n = 0;
		p->ramp = 0;
		p->fbar_init = 1;
		p->settle = 0;
		return 0;
	}

	if (now_ns < p->t0)
		return 0;
	due = (now_ns - p->t0) * p->out_rate / 1000000000ull;
	/* Rebase each second so the product above cannot overflow */
	if (p->out_n >= p->out_rate) {
		p->t0 += 1000000000ull;
		p->out_n -= p->out_rate;
		due = (now_ns - p->t0) * p->out_rate / 1000000000ull;
	}
	if (due <= p->out_n)
		return 0;
	n = (size_t) (due - p->out_n);
	/*
	 * Not called for a long time (the host stalled): what was due then
	 * is late now, and sending it in a lump only queues latency in the
	 * viewer. Forget it. The source kept running, so the buffer is now
	 * over target and the skip below brings it back.
	 */
	if (n > p->out_rate / 10) {
		p->t0 = now_ns;
		p->out_n = 0;
		p->settle = 0;	/* the fill moved by design, not by clock */
		return 0;
	}
	if (n < p->out_rate * SMOLRFB_APIPE_CHUNK_MS / 1000)
		return 0;
	if (n > max)
		n = max;

	/* Far over target: skip to it, crossfading */
	if (p->st == SMOLRFB_APIPE_RUN && !p->xf && !p->disc &&
	    fill > 2 * p->target + p->in_rate * 0.05) {
		p->skip = (double) (int64_t) (fill - p->target);
		p->xf = 1;
		p->stat.skips++;
	}

	/*
	 * Only while running: a dry spell is not a clock to follow. What is
	 * steered on is the fill less what is already owed to the output:
	 * the buffer as it would be had the output been made the instant it
	 * fell due. That takes out the time since the last call, which is
	 * the host's scheduling and the largest noise in the raw fill.
	 */
	if (p->st == SMOLRFB_APIPE_RUN)
		smolrfb_apipe_steer(p, n, fill - (double) (due - p->out_n) *
				    p->step0);

	for (k = 0; k < n; k++) {
		float l, r;

		if (p->st == SMOLRFB_APIPE_DRY) {
			/* Back once there is the target's worth again */
			smolrfb_apipe_cross(p);
			if (smolrfb_apipe_fill(p) >= p->target) {
				p->st = SMOLRFB_APIPE_RUN;
				p->ramp = 0;
				p->fbar_init = 1;
				p->settle = 0;
			}
		}

		/*
		 * Running low: what is left is just enough to fade the
		 * signal itself out, so do that while it is there. Holding
		 * the last sample and fading that is a corner on a sine,
		 * and a thump on anything loud.
		 */
		if (p->st == SMOLRFB_APIPE_RUN && !p->fo &&
		    !smolrfb_apipe_have(p, p->fade))
			p->fo = 1;

		if (p->st == SMOLRFB_APIPE_RUN && !smolrfb_apipe_have(p, 0)) {
			/* Ran out even so: fall back to fading the last frame */
			smolrfb_apipe_dry(p);
			p->dry_n = 0;
			p->fo = 0;
			p->xf = 0;
			p->skip = 0;
		}

		if (p->st == SMOLRFB_APIPE_DRY) {
			/* The last frame, faded to nothing, then nothing */
			float g = 1 - smolrfb_apipe_ramp(p->dry_n, p->fade);

			lr[2 * k] = smolrfb_apipe_clip(p->last[0] * g);
			lr[2 * k + 1] = smolrfb_apipe_clip(p->last[1] * g);
			if (p->dry_n >= p->fade)
				p->last[0] = p->last[1] = 0;
			p->dry_n++;
			continue;
		}

		l = smolrfb_apipe_interp(p, p->pos, 0);
		r = smolrfb_apipe_interp(p, p->pos, 1);
		if (p->xf) {
			float g = smolrfb_apipe_ramp(p->xf, p->xf_len);
			double x = p->pos + p->skip;

			l += (smolrfb_apipe_interp(p, x, 0) - l) * g;
			r += (smolrfb_apipe_interp(p, x, 1) - r) * g;
			if (++p->xf > p->xf_len) {
				p->pos += p->skip;
				p->skip = 0;
				p->xf = 0;
				p->fbar_init = 1;
				p->settle = 0;
			}
		}
		if (p->ramp < p->fade) {
			float g = smolrfb_apipe_ramp(p->ramp++, p->fade);

			l *= g;
			r *= g;
		}
		if (p->fo) {
			float g = 1 - smolrfb_apipe_ramp(p->fo - 1, p->fade);

			l *= g;
			r *= g;
		}
		lr[2 * k] = p->last[0] = smolrfb_apipe_clip(l);
		lr[2 * k + 1] = p->last[1] = smolrfb_apipe_clip(r);
		p->pos += p->step0 * (1 + p->corr);
		if (p->fo && ++p->fo > p->fade) {
			/* Faded out: silence until it refills */
			smolrfb_apipe_dry(p);
			p->dry_n = p->fade;
			p->fo = 0;
			p->last[0] = p->last[1] = 0;
		}
	}

	p->out_n += n;
	p->stat.frames_out += n;

	if (p->st == SMOLRFB_APIPE_DRY &&
	    p->dry_n > p->out_rate * SMOLRFB_APIPE_STOP_MS / 1000) {
		p->st = SMOLRFB_APIPE_STOPPED;
		p->stat.stops++;
		*stopped = 1;
	}

	return n;
}

#ifdef _SMOLRFB_H
/*
 * The usual loop body: follow the rate the viewers want, make what is
 * due and send it, end the stream when the source has gone quiet. With
 * nobody listening it still drains the input, so the buffer is fresh
 * when somebody starts.
 */
static inline void smolrfb_apipe_serve(struct smolrfb_apipe *p, struct smolrfb *s,
				       uint64_t now_ns)
{
	static int16_t buf[2 * 4800];
	uint32_t freq = 0;
	int stopped;
	size_t n;

	if (smolrfb_audio_clients(s, NULL, NULL, &freq))
		smolrfb_apipe_set_rate(p, freq);

	do {
		n = smolrfb_apipe_out(p, now_ns, buf, sizeof(buf) / sizeof(buf[0]) / 2,
				      &stopped);
		if (n)
			smolrfb_audio_push(s, buf, n, p->out_rate);
		if (stopped)
			smolrfb_audio_stop(s);
	} while (n == sizeof(buf) / sizeof(buf[0]) / 2);
}
#endif

#endif /* _SMOLRFB_AUDIO_H */
