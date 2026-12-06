#!/bin/bash
# gate.sh list out: each game of the list ("md|ms|gg|sg|32x|mcd path") in arqGEN and in a reference core
# (Genesis Plus GX; PicoDrive for the 32X), the same buttons pressed in both (input.txt). Per game, a line of
# out/result.tsv: system, game, both cores' seconds, arqGEN's speed against the reference's, the picture's
# match (framecmp) and the sound's pitch, loudness and likeness (pitch). JOBS games at once, FRAMES frames.
# RETRORUN, ARQ, GPGX, PICO and BIOS name the runner, the cores and the BIOS folder; build framecmp and
# pitch first (cc -O2 -o framecmp framecmp.c -lm, and the same for pitch). Each run is capped (capped).
here=$(cd "$(dirname "$0")" && pwd); export here out=$2 frames=${FRAMES:-1800}; mkdir -p "$out"
export retrorun=${RETRORUN:?} arq=${ARQ:?} gpgx=${GPGX:?} pico=${PICO:?} bios=${BIOS:?}
one() {
	local system=${1%% *} path=${1#* } w game ref t0 t1 t2
	w=$out/w-$(echo "$path" | md5sum | cut -c1-10); mkdir -p "$w/rom"
	case $path in
	*.zip) unzip -o -q "$path" -d "$w/rom" 2>/dev/null
		game=$(find "$w/rom" -type f \( -iname '*.md' -o -iname '*.gen' -o -iname '*.bin' -o -iname '*.smd' -o -iname '*.sms' -o -iname '*.gg' -o -iname '*.sg' -o -iname '*.sc' -o -iname '*.32x' \) | sort | head -1);;
	*) game=$path;;
	esac
	ref=$gpgx; [ "$system" = 32x ] && ref=$pico
	if [ -z "$game" ]; then printf '%s\t%s\tNO GAME\n' "$system" "$(basename "$path")"; rm -r "$w"; return; fi
	t0=$(date +%s.%N)
	"$here/capped" timeout 600 "$retrorun" "$ref" "$game" $frames --system "$bios" --input "$here/input.txt" --ppm-every 30 "$w/r" --wav "$w/r.wav" > "$w/r.out" 2>/dev/null
	t1=$(date +%s.%N)
	"$here/capped" timeout 600 "$retrorun" "$arq" "$game" $frames --system "$bios" --input "$here/input.txt" --ppm-every 30 "$w/a" --wav "$w/a.wav" > "$w/a.out" 2>/dev/null
	t2=$(date +%s.%N)
	local ra rr fa fr notes= video audio
	read -r _ fr _ rr _ < <(grep -o '[0-9x]* [0-9.]* fps [0-9]* Hz' "$w/r.out")
	read -r _ fa _ ra _ < <(grep -o '[0-9x]* [0-9.]* fps [0-9]* Hz' "$w/a.out")
	[ -s "$w/r.out" ] || notes="REFERENCE FAILED "
	[ -s "$w/a.out" ] || notes="${notes}ARQGEN FAILED "
	[ -n "$fa" ] && [ -n "$fr" ] && [ "${fa%.*}" != "${fr%.*}" ] && notes="${notes}fps $fa vs $fr "
	video=$("$here/framecmp" "$w" 0 $((frames - 30)) 30 $([ "$system" = mcd ] && echo 300 || echo 90))
	audio=$([ -n "$ra" ] && [ -n "$rr" ] && "$here/pitch" "$w/r.wav" "$rr" "$w/a.wav" "$ra")
	printf '%s\t%s\t%.2f\t%.2f\t%.2f\t%s\t%s\t%s\n' "$system" "$(basename "$path")" "$(echo "$t2 - $t1" | bc)" "$(echo "$t1 - $t0" | bc)" "$(echo "($t1 - $t0) / ($t2 - $t1 + 0.001)" | bc -l)" "$video" "$audio" "$notes"
	rm -r "$w"
}
export -f one
grep . "$1" | xargs -d '\n' -P "${JOBS:-6}" -I{} bash -c 'one "$1"' _ {} | tee "$out/result.tsv"
