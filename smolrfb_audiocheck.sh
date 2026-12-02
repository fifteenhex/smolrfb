#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
#
# smolrfb_audiocheck.sh - every audio test, in parallel, about 35 seconds.
#
#	smolrfb_audiocheck.sh <dir with the built programs> <first port>
#
# Each scenario runs smolrfb_audiotb with one or more
# smolrfb_audioclient.py listeners and judges the result with
# smolrfb_audiocheck.py; see those files for what is measured. Then the
# byte-stream check: smolrfb_samebytes built against this smolrfb.h and
# against the one before audio (samebytes_old, built by the Makefile)
# must send a client that never asks for audio the same bytes.
#
# Prints every report and "audio checks ok", or keeps the work directory
# and says which scenario failed.

bin=$(cd "$1" && pwd)
port=$2
src=$(cd "$(dirname "$0")" && pwd)
work=$(mktemp -d /tmp/smolrfb-audio.XXXXXX)
client="python3 $src/smolrfb_audioclient.py"
check="python3 $src/smolrfb_audiocheck.py"

# scenario <name> <seconds> <ppm> <jitter_ms> <tb mode> <check mode> [client args]
scenario() {
	name=$1 secs=$2 ppm=$3 jit=$4 mode=$5 cmode=$6 p=$port
	shift 6
	port=$((port + 1))
	(
		cd "$work"
		"$bin/smolrfb_audiotb" $p $secs $ppm $jit $mode > $name.tb 2> $name.err &
		srv=$!
		sleep 0.5
		$client $p --seconds $((secs - 1)) --wav $name.wav --log $name.json "$@" \
			> $name.cl 2>&1
		wait $srv
		$check $cmode $ppm $name.wav $name.json $name.tb > $name.chk 2>&1 ||
			touch $name.FAILED
	) &
}

scenario tone_fast	30  1000 10 tone   tone
scenario tone_slow	30 -1000 20 tone   tone
scenario tone_default	30   600 10 tone   tone   --no-set-format
scenario bursts		16  -600 10 bursts bursts
scenario gap		30  1000 10 gap    gap
scenario stall		25 -1000 10 stall  stall
scenario u8_mono	8    600 10 bursts bursts --format 0 --channels 1 --rate 44100
scenario s8_mono	8    600 10 bursts bursts --format 1 --channels 1 --rate 22050
scenario u16		8    600 10 bursts bursts --format 2 --rate 32000
scenario s32		8    600 10 bursts bursts --format 5 --rate 48000

# Two viewers: the first at 48 kHz must not notice the second, at 44.1 kHz
# S32, joining after three seconds and leaving after ten.
p=$port
port=$((port + 1))
(
	cd "$work"
	"$bin/smolrfb_audiotb" $p 26 600 10 tone > two.tb 2> two.err &
	srv=$!
	sleep 0.5
	$client $p --seconds 25 --wav first.wav --log first.json > first.cl 2>&1 &
	sleep 3
	$client $p --seconds 10 --rate 44100 --format 5 --wav second.wav \
		--log second.json > second.cl 2>&1
	wait
	$check tone 600 first.wav first.json two.tb > first.chk 2>&1 || touch first.FAILED
	$check tone2 600 second.wav second.json two.tb > second.chk 2>&1 || touch second.FAILED
) &

# A client that never lists -259, and one that lists it and never enables,
# against a server pushing audio the whole time.
p=$port
port=$((port + 1))
(
	cd "$work"
	for v in old new; do
		for m in no-audio offer-only; do
			"$bin/samebytes_$v" $p 10 2> /dev/null &
			sleep 0.5
			$client $p --seconds 8 --$m --keys 20 --raw $v-$m.bin \
				> $v-$m.cl 2>&1 || touch $v-$m.FAILED
			wait
		done
	done
	{
		if cmp -s old-no-audio.bin new-no-audio.bin; then
			echo "same bytes: a client that never lists -259 gets the" \
			     "identical $(wc -c < new-no-audio.bin) bytes from the" \
			     "old and new smolrfb"
		else
			echo "FAIL: the byte stream changed for a client without audio"
			touch samebytes.FAILED
		fi
		# Listing -259 and never enabling costs the ack and nothing else:
		# FramebufferUpdate, one rectangle, 0,0 320x200, encoding -259
		if python3 -c '
import sys
old = open("old-offer-only.bin", "rb").read()
new = open("new-offer-only.bin", "rb").read()
ack = bytes.fromhex("00000001" "00000000" "014000c8" "fffffefd")
sys.exit(not (new[:16] == ack and new[16:] == old))'; then
			echo "same bytes: listing -259 without enabling adds the" \
			     "16-byte ack in front and changes nothing else"
		else
			echo "FAIL: listing -259 without enabling changed more than the ack"
			touch samebytes.FAILED
		fi
	} > samebytes.chk
) &

wait

cd "$work"
for f in *.chk; do
	echo "== ${f%.chk}"
	cat "$f"
done
if ls *.FAILED > /dev/null 2>&1; then
	echo "FAILED: $(ls *.FAILED | sed 's/.FAILED//' | tr '\n' ' ')-- see $work"
	exit 1
fi
rm -rf "$work"
echo "audio checks ok"
