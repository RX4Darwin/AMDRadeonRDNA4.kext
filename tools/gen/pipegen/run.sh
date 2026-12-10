#!/bin/bash
#
# Regenerate src/pipe2_linux.inc: the register sequence that lights a second
# display pipe (src/pipe2.hpp), taken from Linux's amdgpu display core by
# running it, not by reading it. Also the two references the host test holds
# the driver's DisplayPort code against: test/ref/dp_retime_linux.inc (a mode
# switch on a trained link) and test/ref/dp_train_linux.inc (link training).
#
#   tools/gen/pipegen/run.sh <linux tree> [init | drr | audio | bootdp | pipe dig link hpd  hactive hfront hsync hback
#                                      vactive vfront vsync vback  khz hpositive vpositive vic]
#
# Without a configuration it writes the tables for this project's card: pipe 1
# at CEA 1920x1080@60 (VIC 16) through DIG2 on link 2 (UNIPHY C, HPD3) into
# src/pipe2_linux.inc, through DIG3 on link 3 (HPD4), the other HDMI
# connector, into src/pipe2_linux_hpd4.inc, and for the DisplayPort connectors
# through DIG0 on link 0 (HPD1) and DIG1 on link 1 (HPD2) into
# src/pipe2_linux_dp1.inc and _dp2.inc. With one it writes only the first.
#
# The Linux tree is lib/linux, a submodule at the commit the checked-in tables were made from (sparse, one commit deep,
# "update = none" so that a recursive clone does not fetch all of Linux): tools/build/fetch-linux.sh sets it up.
#
# How it works: pipegen.c includes dcn401_resource.c for Linux's own register
# tables and block constructors, builds one fake pipe (stream, plane, link),
# and calls Linux's dce110_apply_single_controller_ctx_to_hw, link_set_dpms_on
# and dcn401_program_pipe on it, with the HUBP values from Linux's DML 2.1,
# then link_set_dpms_off and link_set_dpms_on again for display sleep and wake.
# rec.c stands in for the register helpers and records. Linux functions that
# nothing on this path reaches are stubbed to abort if called; the few listed
# in linux-noops.txt return 0 (each is a query that is false on this path).
# mkinc.py names every register from Linux's header and refuses a table that
# leaves the blocks of the pipe being lit. For mode switching on the lit pipe
# the same is run once per mode of modes.txt, and the table gets the values
# of the registers that change with the mode.
#
set -e
here=$(cd "$(dirname "$0")" && pwd)
repo=$(cd "$here/../../.." && pwd)
L=${1:?usage: run.sh <linux tree> [configuration]}
shift
AMD=$L/drivers/gpu/drm/amd
D=$AMD/display
M=$D/dc/dml2_0/dml21
HDR=$AMD/include/asic_reg/dcn/dcn_4_1_0_offset.h
[ -f "$HDR" ] && [ -f "$L/include/linux/hdmi.h" ] || { echo "$L: not the Linux tree described in $0" >&2; exit 2; }
B=${PIPEGEN_BUILD:-${TMPDIR:-/tmp}/pipegen-build}
mkdir -p "$B/obj"

# -O0 and no inlining: rec.c names each step after the Linux function that made it (dladdr on the caller).
# CONFIG_DRM_AMD_DC_FP is what every DCN build of amdgpu has: without it DC leaves out, among other things,
# the scaler library that DCN 4.01's DPP takes its output rectangle from (the first table was built without,
# and lit a plane with a 0x0 rectangle: black).
CF="-std=gnu11 -O0 -g -w -fno-omit-frame-pointer -fno-inline -fno-strict-aliasing -fwrapv
    -Wno-error=implicit-function-declaration -include limits.h -Dnoinline_for_stack= -DCONFIG_DRM_AMD_DC_FP=1"
INC="-I$here/shim/include -I$here"
for d in dc/inc dc/inc/hw dc/clk_mgr dc/hwss dc/resource dc/dsc dc/optc dc/dpp dc/hubbub dc/dccg dc/hubp dc/dio \
         dc/dwb dc/hpo dc/mmhubbub dc/mpc dc/opp dc/pg dc/soc_and_ip_translator modules/inc dmub/inc . include dc \
         amdgpu_dm dc/link dc/link/hwss dc/link/protocols; do INC="$INC -I$D/$d"; done
INC="$INC -I$AMD/include/asic_reg -I$AMD/include -I$L/include"
for d in inc inc/bounding_boxes src/dml2_top src/dml2_core src/dml2_dpmm src/dml2_mcg src/dml2_pmo \
         src/dml2_standalone_libraries src/inc src/dml2_cga src/dml2_utm_soc_bb .; do INC="$INC -I$M/$d"; done

objs=""
cc() { # source, object: compile if the object is older
	[ "$2" -nt "$1" ] || clang $CF $INC -c "$1" -o "$2"
	objs="$objs $2"
}
cc "$here/pipegen.c" "$B/obj/pipegen.o"
cc "$here/rec.c" "$B/obj/rec.o"
while read -r f; do cc "$D/$f" "$B/obj/L_$(echo "$f" | tr / _ | sed 's/\.c$/.o/')"; done < "$here/linux-sources.txt"
cc "$L/drivers/gpu/drm/display/drm_dsc_helper.c" "$B/obj/L_drm_dsc_helper.o"   # DSC's PPS (the "dsc" scenario)
for f in $(find "$M/src" -name '*.c' ! -name dml2_top_legacy.c | sort); do cc "$f" "$B/obj/M_$(basename "$f" .c).o"; done

# Whatever is still undefined is Linux code this path never reaches: stub it.
: > "$B/stubs.c"
for pass in 1 2; do
	clang -std=gnu11 -w -c "$B/stubs.c" -o "$B/obj/stubs.o"
	if clang $objs "$B/obj/stubs.o" -o "$B/pipegen" -lm 2> "$B/link.err"; then break; fi
	grep -o '^  "_[A-Za-z0-9_]*"' "$B/link.err" | tr -d ' "' | sed 's/^_//' | sort -u > "$B/undef.txt"
	[ $pass = 1 ] && [ -s "$B/undef.txt" ] || { cat "$B/link.err" >&2; exit 1; }
	{	echo '#include <stdio.h>'; echo '#include <stdlib.h>'
		while read -r s; do
			if grep -qx "$s" "$here/linux-noops.txt"; then echo "long $s(void) { return 0; }"
			else echo "void $s(void) { fprintf(stderr, \"pipegen: Linux called $s, which is only a stub here\\n\"); abort(); }"; fi
		done < "$B/undef.txt"; } > "$B/stubs.c"
done

# "init": dcn401_init_hw on display hardware with nothing running (pipegen.c sequence_init), into
# src/dcn_init_linux.inc (mkinit.py); nothing else is made.
if [ "${1:-}" = init ]; then
	"$B/pipegen" init > "$B/init.txt"
	python3 "$here/mkinit.py" "$HDR" "$B/init.txt" "$(git -C "$L" rev-parse HEAD)" > "$B/dcn_init_linux.inc"
	cp -f "$B/dcn_init_linux.inc" "$repo/src/dcn_init_linux.inc"
	echo "wrote src/dcn_init_linux.inc"
	exit 0
fi

# "drr": variable refresh on, off and its per-flip trigger (pipegen.c sequence_drr) for each pipe, into
# src/drr_linux.inc (mkdrr.py). Also part of the full run.
drr_table() {
	for p in 0 1 2 3; do
		"$B/pipegen" drr $p $p $p $((p + 1))  1920 48 32 80  1080 3 5 37  333070 1 0 0 > "$B/drr$p.txt"
	done
	python3 "$here/mkdrr.py" "$(git -C "$L" rev-parse HEAD)" "$B"/drr[0-3].txt > "$B/drr_linux.inc"
	cp -f "$B/drr_linux.inc" "$repo/src/drr_linux.inc"
	echo "wrote src/drr_linux.inc"
}
if [ "${1:-}" = drr ]; then
	drr_table
	exit 0
fi

# "audio": audio on a lit DisplayPort stream (pipegen.c sequence_audio) through each stream encoder DIG0-3 and its
# Azalia endpoint (the Samsung's 2560x1440@144 and EDID audio; the kext puts in the monitor's own), into
# src/audio_linux.inc (mkaudio.py; docs/audio-plan.md). PIPEGEN_AUDIO="<sink>": the reference test/ref/audio_*.txt.
if [ "${1:-}" = audio ]; then
	for d in 0 1 2 3; do
		"$B/pipegen" audio $d $d $d $((d + 1))  2560 48 32 80  1440 3 5 95  604250 1 0 0 > "$B/audio$d.txt"
	done
	python3 "$here/mkaudio.py" "$(git -C "$L" rev-parse HEAD)" "$B"/audio[0-3].txt > "$B/audio_linux.inc"
	cp -f "$B/audio_linux.inc" "$repo/src/audio_linux.inc"
	echo "wrote src/audio_linux.inc"
	exit 0
fi

# "dp21": 128b/132b UHBR13.5 over HPO (4K144 uncompressed with FFE preset 0/3, and 4K240 with DSC + ODM 2:1).
if [ "${1:-}" = dp21 ]; then
	PIPEGEN_BPC=10 "$B/pipegen" dp21 0  0 0 0 1  3840 48 32 80  2160 3 5 146  1332750 1 0 0 > "$B/dp21_4k144_ffe0.txt"
	PIPEGEN_BPC=10 "$B/pipegen" dp21 3  0 0 0 1  3840 48 32 80  2160 3 5 146  1332750 1 0 0 > "$B/dp21_4k144_ffe3.txt"
	PIPEGEN_ODM2=1 PIPEGEN_BPC=10 "$B/pipegen" dp21 0 dsc  0 0 0 1  3840 176 88 150  2160 127 8 75  2418370 1 0 0 > "$B/dp21_4k240_dsc.txt"
	echo "wrote $B/dp21_4k144_ffe0.txt $B/dp21_4k144_ffe3.txt $B/dp21_4k240_dsc.txt"
	exit 0
fi

# table <file under src> [dplink <sink>] <configuration>: one table. With "dplink a 0 0" it is for a DisplayPort
# stream, the link trained against the simulated sink that needs no lane adjustment.
table() {
	out=$1; shift
	pre=""
	if [ "$1" = dplink ]; then pre="$1 $2 $3 $4"; shift 4; fi
	if [ "$1" = dsc ]; then pre="$pre $1"; shift; fi
	if [ "$1" = dpdual ]; then pre="$1"; shift; fi
	if [ "$1" = y420 ]; then pre="$pre $1"; shift; fi
	# shellcheck disable=SC2086
	"$B/pipegen" $pre "$@" > "$B/trace.txt"

	# The same pipe in each mode of modes.txt, with the plane on the surface of the lit mode (as after a mode
	# switch): mkinc.py keeps the registers that differ from mode to mode. The lit mode itself comes first.
	mkdir -p "$B/modes"
	command rm -f "$B"/modes/*.txt
	# shellcheck disable=SC2086
	"$B/pipegen" $pre on "$5" "$9" "$@" > "$B/modes/00.txt"
	n=0
	while read -r line; do
		mode=${line%%#*}
		[ -n "${mode// /}" ] || continue
		n=$((n + 1)); f=$B/modes/$(printf %02d $n).txt
		# shellcheck disable=SC2086
		if ! "$B/pipegen" $pre on "$5" "$9" "${@:1:4}" $mode > "$f" 2> "$B/mode.err"; then
			command rm -f "$f"
			grep -q 'DML: mode not supported' "$B/mode.err" || { cat "$B/mode.err" >&2; exit 1; }
			echo "modes.txt: DML does not support${line##*#}: it stays on the 25 % rule"
		fi
	done < <([ -n "${MODES_NONE:-}" ] || cat "$here/modes.txt" ${MODES_MORE:+"$here/$MODES_MORE"})

	# A 4:2:0 table also gets what changes with the encoding: the same pipe and timing lit in RGB.
	rgb=""
	if [[ " $pre " == *" y420 "* ]]; then
		# shellcheck disable=SC2086
		"$B/pipegen" ${pre/ y420/} "$@" > "$B/rgb.txt"
		rgb=$B/rgb.txt
	fi
	MKINC_RGB=$rgb python3 "$here/mkinc.py" "$HDR" "$B/trace.txt" "$(git -C "$L" rev-parse HEAD)" "$B"/modes/*.txt \
		> "$B/$out"
	cp -f "$B/$out" "$repo/src/$out"
	echo "wrote src/$out ($(grep -c "^	{ '" "$repo/src/$out") entries)"
}

# "bootdp": only the boot display's table, pipe2_linux_p0_dp1_uhd.inc (after an edit of modes-boot-dp.txt).
if [ "${1:-}" = bootdp ]; then
	MODES_MORE=modes-boot-dp.txt table pipe2_linux_p0_dp1_uhd.inc   dplink a 0 0  0 0 0 1  3840 48 32 80  2160 3 5 54  533250 1 0 0
	exit 0
fi

# Without a configuration: one table for each connector of this project's card (two HDMI, two DisplayPort, and the
# DisplayPort ones again for an HDMI monitor behind a passive DP++ adapter), all for pipe 1 at CEA 1920x1080@60. src/pipe2.cpp picks the one for the connector the second display is on.
if [ $# -eq 0 ]; then
	table pipe2_linux.inc       1 2 2 3  1920 88 44 148  1080 4 5 36  148500 1 1 16
	table pipe2_linux_hpd4.inc  1 3 3 4  1920 88 44 148  1080 4 5 36  148500 1 1 16
	table pipe2_linux_dp1.inc   dplink a 0 0  1 0 0 1  1920 88 44 148  1080 4 5 36  148500 1 1 16
	table pipe2_linux_dp2.inc   dplink a 0 0  1 1 1 2  1920 88 44 148  1080 4 5 36  148500 1 1 16
	table pipe2_linux_dp1_tmds.inc  dpdual  1 0 0 1  1920 88 44 148  1080 4 5 36  148500 1 1 16
	table pipe2_linux_dp2_tmds.inc  dpdual  1 1 1 2  1920 88 44 148  1080 4 5 36  148500 1 1 16
	# The same six for pipes 2 and 3, the third and fourth display.
	for p in 2 3; do
		table pipe2_linux_p${p}_hpd3.inc       $p 2 2 3  1920 88 44 148  1080 4 5 36  148500 1 1 16
		table pipe2_linux_p${p}_hpd4.inc       $p 3 3 4  1920 88 44 148  1080 4 5 36  148500 1 1 16
		table pipe2_linux_p${p}_dp1.inc        dplink a 0 0  $p 0 0 1  1920 88 44 148  1080 4 5 36  148500 1 1 16
		table pipe2_linux_p${p}_dp2.inc        dplink a 0 0  $p 1 1 2  1920 88 44 148  1080 4 5 36  148500 1 1 16
		table pipe2_linux_p${p}_dp1_tmds.inc   dpdual  $p 0 0 1  1920 88 44 148  1080 4 5 36  148500 1 1 16
		table pipe2_linux_p${p}_dp2_tmds.inc   dpdual  $p 1 1 2  1920 88 44 148  1080 4 5 36  148500 1 1 16
	done
	# The HDMI connectors again, each pipe lit at CEA 3840x2160@60 (VIC 97): an HDMI 2.0 sink, scrambled, with
	# DISPCLK raised (src/clk.cpp). The pipe is lit at its largest mode, so a 4K display needs its own table.
	for p in 1 2 3; do
		table pipe2_linux_p${p}_hpd3_uhd.inc   $p 2 2 3  3840 176 88 296  2160 8 10 72  594000 1 1 97
		table pipe2_linux_p${p}_hpd4_uhd.inc   $p 3 3 4  3840 176 88 296  2160 8 10 72  594000 1 1 97
		# and the DisplayPort connectors with an HDMI sink behind a passive DP++ adapter
		table pipe2_linux_p${p}_dp1_tmds_uhd.inc   dpdual  $p 0 0 1  3840 176 88 296  2160 8 10 72  594000 1 1 97
		table pipe2_linux_p${p}_dp2_tmds_uhd.inc   dpdual  $p 1 1 2  3840 176 88 296  2160 8 10 72  594000 1 1 97
		# and in YCbCr 4:2:0, at 297 MHz on the link, for an adapter that carries no more than 300 MHz: what
		# amdgpu falls back to (force_yuv420_output) for a sink that takes VIC 97 in 4:2:0
		table pipe2_linux_p${p}_dp1_tmds_y420.inc   dpdual y420  $p 0 0 1  3840 176 88 296  2160 8 10 72  594000 1 1 97
		table pipe2_linux_p${p}_dp2_tmds_y420.inc   dpdual y420  $p 1 1 2  3840 176 88 296  2160 8 10 72  594000 1 1 97
		# and with a DisplayPort sink, at CVT reduced blanking 3840x2160@60 (a 4K monitor's preferred timing on
		# DisplayPort): no scrambling, the link trained for it at run time
		table pipe2_linux_p${p}_dp1_uhd.inc   dplink a 0 0  $p 0 0 1  3840 48 32 80  2160 3 5 54  533250 1 0 0
		table pipe2_linux_p${p}_dp2_uhd.inc   dplink a 0 0  $p 1 1 2  3840 48 32 80  2160 3 5 54  533250 1 0 0
	done
	# Pipe 0 itself on the first DisplayPort connector, at the timing the GOP lights the boot display with: what
	# lights it again after the display hardware was started from nothing (src/dcninit.cpp, rdna4-dcninit).
	# Its own monitor's modes besides modes.txt (MODES_MORE): the boot display's mode switches use this table's.
	MODES_MORE=modes-boot-dp.txt table pipe2_linux_p0_dp1_uhd.inc   dplink a 0 0  0 0 0 1  3840 48 32 80  2160 3 5 54  533250 1 0 0
	# The card tests of DSC (rdna4-dscboot, docs/dsc-plan.md): pipe 0 lit again by the cold start for the rig's Samsung (its
	# DPCD 0x060 DSC caps) on four HBR3 lanes, one mode each: 1 = 3840x2160@144 with DSC; 2 = 3840x2160@60 with DSC forced
	# on and four slices (the 2-slice caps bit hidden); 3 = 3840x2160 at 729 MHz without DSC (two pixels a cycle).
	PIPEGEN_DSC_CAPS=012100762b010100000f0e0108000000 MODES_NONE=1 \
		table pipe2_linux_p0_dp1_dsc144.inc  dplink d 0 0 dsc  0 0 0 1  3840 48 32 80  2160 3 5 146  1332750 1 0 0
	# 4 = the 144 Hz one at 10 bits a component, as Linux runs it (test/ref/dsc_linux_4k144_snapshot.txt).
	PIPEGEN_DSC_CAPS=012100762b010100000f0e0108000000 PIPEGEN_BPC=10 MODES_NONE=1 \
		table pipe2_linux_p0_dp1_dsc144_10.inc  dplink d 0 0 dsc  0 0 0 1  3840 48 32 80  2160 3 5 146  1332750 1 0 0
	PIPEGEN_DSC_CAPS=0121007629010100000f0e0108000000 PIPEGEN_DSC_FORCE=1 MODES_NONE=1 \
		table pipe2_linux_p0_dp1_dsc60.inc   dplink d 0 0 dsc  0 0 0 1  3840 48 32 80  2160 3 5 54  533250 1 0 0
	PIPEGEN_DP_LINK="4 30" MODES_NONE=1 \
		table pipe2_linux_p0_dp1_hi.inc      dplink a 0 0  0 0 0 1  3840 48 32 80  2160 3 5 54  729000 1 0 0
else
	table pipe2_linux.inc "$@"
fi

drr_table

# The reference for the host test of the DisplayPort mode switch (src/modeset.cpp): the same Linux code
# retiming a lit DP stream on pipe 0 to 2560x1440@60 (CVT reduced blanking).
"$B/pipegen" dp 0 0 0 1  2560 48 32 80  1440 3 5 33  241500 1 0 0 > "$B/dp-trace.txt"
python3 "$here/mkgolden.py" "$B/dp-trace.txt" "$(git -C "$L" rev-parse HEAD)" > "$B/dp_retime_linux.inc"
cp -f "$B/dp_retime_linux.inc" "$repo/test/ref/dp_retime_linux.inc"
echo "wrote test/ref/dp_retime_linux.inc"

# The reference for the host test of DisplayPort link training (src/dptrain.cpp, src/dpphy.cpp): Linux lighting
# a DisplayPort stream on pipe 1, four lanes at HBR2, against simulated sinks ("kind:swing:pre", see pipegen.c)
# that ask for different lane drive, through DIG0 on link 0 (HPD1); a:1:3 never equalises: Linux's four
# attempts. The last run is through DIG1 on link 1 (HPD2), for the link encoder's register addresses.
runs=""
for sink in a:0:0 a:1:0 a:2:1 a:0:2 a:3:0 a:1:3 b:0:0 b:1:1 c:0:0 c:2:0 a:1:0:1; do
	IFS=: read -r kind swing pre link <<< "$sink"
	link=${link:-0}
	"$B/pipegen" dplink "$kind" "$swing" "$pre"  1 "$link" "$link" $((link + 1))  2560 48 32 80  1440 3 5 33  241500 1 0 0 \
		> "$B/train-$kind-$swing-$pre-$link.txt"
	runs="$runs $kind:$swing:$pre:$B/train-$kind-$swing-$pre-$link.txt"
done
# shellcheck disable=SC2086
python3 "$here/mktrain.py" "$(git -C "$L" rev-parse HEAD)" $runs > "$B/dp_train_linux.inc"
cp -f "$B/dp_train_linux.inc" "$repo/test/ref/dp_train_linux.inc"
echo "wrote test/ref/dp_train_linux.inc"

# The reference for the host test of DSC (src/dsc.cpp, docs/dsc-plan.md step 3): Linux lighting a compressed DisplayPort
# stream on pipe 1 (DIG0, link 0, HPD1) for a sink with a DSC 1.2 decoder (kind d), on links from HBR3 x4 down to HBR3 x1.
# mkdsc.py keeps the DSC engine's registers, the OPTC's bytes per pixel and slice width, and the PPS packets.
runs=""
n=0
while read -r lanes rate t; do
	n=$((n + 1))
	# shellcheck disable=SC2086
	PIPEGEN_DP_LINK="$lanes $rate" "$B/pipegen" dplink d 0 0 dsc 1 0 0 1 $t 0 > "$B/dsc-$n.txt"
	runs="$runs $lanes:$rate:$B/dsc-$n.txt"
done <<'TIMINGS'
4 30 3840 176 88 296 2160 8 10 72 1188000 1 1
4 30 3840 48 32 80 2160 3 5 146 1332750 1 0
4 20 3840 176 88 296 2160 8 10 72 1188000 1 1
4 20 3840 48 32 80 2160 3 5 146 1332750 1 0
2 20 3840 176 88 296 2160 8 10 72 594000 1 1
2 20 2560 48 32 80 1440 3 5 33 645000 1 0
2 30 3840 176 88 296 2160 8 10 72 1188000 1 1
2 30 3840 48 32 80 2160 3 5 146 1332750 1 0
2 30 2560 48 32 80 1440 3 5 33 645000 1 0
1 30 3840 176 88 296 2160 8 10 72 594000 1 1
1 30 2560 48 32 80 1440 3 5 33 645000 1 0
TIMINGS
# shellcheck disable=SC2086
python3 "$here/mkdsc.py" "$(git -C "$L" rev-parse --short=12 HEAD)" $runs > "$B/dsc_regs_linux.inc"
cp -f "$B/dsc_regs_linux.inc" "$repo/test/ref/dsc_regs_linux.inc"
echo "wrote test/ref/dsc_regs_linux.inc ($n timings)"
