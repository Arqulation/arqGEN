#!/bin/bash
# gate.sh list [frames]: each game of the list in ares (aresrun) and here (genrun), buttons pressed on
# a schedule: every frame's picture and every sound chip's samples compared. A line of the list is
# "ms|gg|md|mcd|32x|sg|col <path to a game, or a .zip of one>". ARESRUN and GENRUN name the two programs,
# OUT where the work goes (default /tmp/arq_gen-gate), JOBS how many games run at once (default 4).
# TIMEOUT how many seconds a run may take (default 900). Zips are unpacked into OUT, never beside the game.
# BIOS is a ColecoVision's BIOS (whose wait states, which ares hasn't, are left out here).
here=$(cd "$(dirname "$0")" && pwd); frames=${2:-1800}; out=${OUT:-/tmp/arq_gen-gate}; mkdir -p "$out"
aresrun=${ARESRUN:-$here/../build-ref/b/aresrun}; genrun=${GENRUN:-$here/../build/genrun}
one() {
	local system=${1%% *} path=${1#* } n w game r a
	n=$(basename "$path" | tr -cd 'A-Za-z0-9' | cut -c1-40)-$(echo "$path" | md5sum | cut -c1-6); w=$out/$n; mkdir -p "$w/rom"
	case $path in
	*.zip) unzip -o -q "$path" -d "$w/rom"; game=$(find "$w/rom" -type f \( -iname '*.sms' -o -iname '*.gg' -o -iname '*.sg' -o -iname '*.sc' -o -iname '*.col' -o -iname '*.md' -o -iname '*.gen' -o -iname '*.bin' \) | sort | head -1); [ $system = mcd ] && game=$(find "$w/rom" -type f \( -iname '*.md' -o -iname '*.gen' \) | head -1); [ $system = 32x ] && game=$(find "$w/rom" -type f \( -iname '*.32x' -o -iname '*.bin' -o -iname '*.md' \) | sort | head -1);;
	*) game=$path;;
	esac
	# A cartridge that comes with a disc (MSU-MD, "Mode 1 CD"): the disc in the form ares reads.
	local disc=; if [ $system = mcd ] && cue=$(find "$w/rom" -type f -iname '*.cue' | head -1) && [ -n "$cue" ] && [ "$game" != "${game%.md}" ]; then
		python3 "$here/cuesplit.py" "$cue" "$w/rom/split"; disc=$w/rom/split/disc.cue
	fi
	(cd "$w" && DISC=$disc INPUT=1 FRAMELOG=$w/a.f AUDIOOUT=$w/a timeout ${TIMEOUT:-900} "$aresrun" $system "$game" $frames > "$w/a.out" 2>&1)
	(cd "$w" && NOWAIT=1 DISC=$disc INPUT=1 FRAMELOG=$w/m.f AUDIOOUT=$w/m timeout ${TIMEOUT:-900} "$genrun" $system "$game" $frames > "$w/m.out" 2>&1)
	r=same
	[ -s "$w/a.f" ] && [ "$(wc -l < "$w/a.f")" = "$frames" ] || r="NO REFERENCE"
	if [ "$r" = same ]; then
		# ares names its Korea board without bank switching Korea_NB but runs it as Korea (cartridge.cpp).
		[ "$(head -1 "$w/a.out" | sed 's/^board=Korea_NB /board=Korea /')" = "$(head -1 "$w/m.out")" ] || r="GAME $(head -1 "$w/a.out") / $(head -1 "$w/m.out")"
		cmp -s "$w/a.f" "$w/m.f" || r="PICTURE from frame $(diff "$w/a.f" "$w/m.f" | sed -n 2p | cut -d' ' -f2)"
		for chip in PSG YM2612 PCM CD-DA PWM; do
			[ -e "$w/a.$chip" ] || [ -e "$w/m.$chip" ] || continue
			a=$(python3 "$here/audiocmp.py" "$w/a.$chip" "$w/m.$chip" $({ [ $system = gg ] && [ $chip = PSG ]; } || [ $chip = YM2612 ] || [ $chip = PCM ] || [ $chip = CD-DA ] || [ $chip = PWM ] && echo 2 || echo 1) $([ $chip = PWM ] && echo 0) 2>&1)
			[ "$a" = same ] || r="$r, $chip $a"
		done
	fi
	distinct=$(cut -d' ' -f2 "$w/m.f" 2>/dev/null | sort -u | wc -l)
	echo "$system $(basename "$path" | cut -c1-60): $r ($(sed -n 's/^board=\([^ ]*\) region=\([^ ]*\).*/\1 \2/p' "$w/m.out"), $distinct pictures)"
	rm -rf "$w/rom" "$w"/a.PSG "$w"/m.PSG "$w"/a.YM2413 "$w"/m.YM2413 "$w"/a.YM2612 "$w"/m.YM2612 "$w"/a.PCM "$w"/m.PCM "$w"/a.CD-DA "$w"/m.CD-DA "$w"/a.PWM "$w"/m.PWM
}
export -f one; export here frames out aresrun genrun
grep -v '^#' "$1" | grep . | xargs -d '\n' -P "${JOBS:-4}" -I{} bash -c 'one "$1"' _ {} | tee "$out/result.txt"
echo "same: $(grep -c ': same' "$out/result.txt") of $(grep -c . "$out/result.txt")"
