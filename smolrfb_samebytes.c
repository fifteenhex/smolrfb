// SPDX-License-Identifier: GPL-3.0-or-later

/*
 * smolrfb_samebytes - a server whose byte stream depends only on the client.
 *
 *	smolrfb_samebytes <port> <seconds>
 *
 * Exits when its first client leaves, or after <seconds>.
 *
 * A gradient, and a patch painted and damaged for every key the client
 * presses, at a place and in a colour the keysym decides. Nothing depends
 * on time, so the same client script gets the same bytes -- which is how
 * the check proves that a client that never asks for audio sees exactly
 * the stream it saw before audio existed: build this against the old
 * smolrfb.h and the new one and compare.
 *
 * Built against a smolrfb.h with audio, it also pushes 10 ms of a tone
 * every poll, the whole time, for nobody to hear.
 */
#include "smolrfb.h"

#define WIDTH	320
#define HEIGHT	200

static uint32_t framebuffer[WIDTH * HEIGHT];
static struct smolrfb server;

static void key(void *user, uint32_t keysym, int down)
{
	int px = (int) (keysym * 8) % (WIDTH - 16), x, y;

	if (!down)
		return;
	for (y = 0; y < 16; y++)
		for (x = 0; x < 16; x++)
			framebuffer[(40 + y) * WIDTH + px + x] = keysym * 0x10305u;
	smolrfb_damage(&server, px, 40, 16, 16);
}

int main(int argc, char **argv, char **envp)
{
	struct smolrfb_input input = { .key = key };
	int port = argc > 1 ? atoi(argv[1]) : 5900;
	int polls = (argc > 2 ? atoi(argv[2]) : 5) * 100;
	int x, y, ret, seen = 0;

	for (y = 0; y < HEIGHT; y++)
		for (x = 0; x < WIDTH; x++)
			framebuffer[y * WIDTH + x] = ((x * 255 / WIDTH) << 16) |
						     ((y * 255 / HEIGHT) << 8) | 0x40;

	ret = smolrfb_open(&server, NULL, port, WIDTH, HEIGHT, "smolrfb", &input);
	if (ret) {
		printf("smolrfb_open() failed: %d\n", ret);
		return 1;
	}
	smolrfb_framebuffer(&server, framebuffer);

	while (polls--) {
#ifdef SMOLRFB_ENC_QEMU_AUDIO
		static int16_t tone[2 * 480];
		int k;

		for (k = 0; k < 480; k++)
			tone[2 * k] = tone[2 * k + 1] = (int16_t) ((k % 48) * 1000 - 24000);
		smolrfb_audio_push(&server, tone, 480, 48000);
#endif
		ret = smolrfb_poll(&server, 10);
		if (ret < 0)
			return 1;
		if (ret)
			seen = 1;
		else if (seen)
			break;
	}
	smolrfb_close(&server);

	return 0;
}
