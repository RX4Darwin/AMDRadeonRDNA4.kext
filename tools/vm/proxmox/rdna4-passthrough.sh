#!/bin/bash
# Host-side steps for passing a Navi 48 card (RX 9070 XT / 9070, Radeon AI PRO R9700) through to a macOS VM with this
# driver (docs/passthrough-proxmox.md). Run as root on the host, from the VM's pre-start hookscript, in this order:
#
#   rdna4-passthrough.sh amdgpucycle <gpu>   the host's amdgpu brings the card up and shuts it down once
#   rdna4-passthrough.sh smallbar    <gpu>   VRAM BAR -> 256 MB (macOS stopped in its PCI setup with a 32 GB one)
#   rdna4-passthrough.sh coldreset   <gpu>   secondary bus reset under the card's switch; refuse a card whose PSP sOS still runs
#
# <gpu> is the GPU's address, e.g. 0000:03:00.0. The card's own PCIe switch port above it is found from sysfs.
#
# Why amdgpucycle: a bus reset does not reset all of the card. After one VM run (stopped hard, so the guest never shut the
# PMFW down) the next PMFW start in the guest dropped the card off the bus and froze the whole host, on every second VM start
# of a host boot (R9700 on Z690, Proxmox VE 9.2 / Linux 7.0). amdgpu starts such a card cleanly and its unbind leaves it in a
# state the next start survives: no freeze in the VM starts since.
set -euo pipefail
CMD=${1:?usage: $0 amdgpucycle|smallbar|coldreset <gpu>}
GPU=${2:?gpu address, e.g. 0000:03:00.0}
D=/sys/bus/pci/devices/$GPU
[ -e "$D" ] || { echo "rdna4-passthrough: no PCI device $GPU" >&2; exit 1; }
[ "$(cat $D/vendor)" = 0x1002 ] || { echo "rdna4-passthrough: $GPU is not AMD" >&2; exit 1; }

# The path above the GPU: .../<switch upstream>/<switch downstream>/<gpu>
mapfile -t CHAIN < <(readlink -f "$D" | tr '/' '\n' | grep -E '^[0-9a-f]{4}:[0-9a-f]{2}:[0-9a-f]{2}\.[0-9]$')
n=${#CHAIN[@]}
[ "$n" -ge 3 ] || { echo "rdna4-passthrough: expected the card's switch ports above $GPU; found ${CHAIN[*]}" >&2; exit 1; }
DN=${CHAIN[$((n-2))]}

say() { local m="rdna4-passthrough $CMD: $*"; echo "$m"; echo "<6>$m" > /dev/kmsg 2>/dev/null || true; }

case "$CMD" in
amdgpucycle)
	# The card is on vfio-pci again afterwards (smallbar binds it), so other VMs that use it see no change.
	[ -L "$D/driver" ] && echo "$GPU" > "$D/driver/unbind"
	echo amdgpu > "$D/driver_override"
	modprobe amdgpu
	if timeout 60 sh -c "echo $GPU > /sys/bus/pci/drivers/amdgpu/bind"; then
		sleep 2
		timeout 60 sh -c "echo $GPU > /sys/bus/pci/drivers/amdgpu/unbind"
		say "amdgpu bound and unbound"
	else
		say "amdgpu did not bind"
	fi
	echo > "$D/driver_override"
	;;
smallbar)
	cur=$(lspci -vv -s "$GPU" | sed -n 's/.*BAR 0: current size: \([0-9]*[MG]B\).*/\1/p')
	if [ "$cur" = 256MB ] && [ "$(basename "$(readlink "$D/driver" 2>/dev/null)")" = vfio-pci ]; then
		say "BAR0 already 256 MB"; exit 0
	fi
	[ -L "$D/driver" ] && echo "$GPU" > "$D/driver/unbind"
	[ "$cur" = 256MB ] || echo 8 > "$D/resource0_resize"   # 2^8 MB (amdgpu leaves it at the whole VRAM)
	echo "$GPU" > /sys/bus/pci/drivers/vfio-pci/bind
	say "BAR0 $cur -> $(lspci -vv -s "$GPU" | sed -n 's/.*BAR 0: current size: \([0-9]*[MG]B\).*/\1/p')"
	;;
coldreset)
	# The GPU's own bus reset is refused (its HDMI audio function shares the bus): reset the switch port's secondary bus,
	# which holds only the GPU's functions. Then look at the PSP: the driver reuses a running sOS rather than reset the card.
	B=/sys/bus/pci/devices/$DN
	kids=$(ls -d "$B"/????:??:??.? | xargs -n1 basename | sed 's/\.[0-9]$//' | sort -u)
	[ "$kids" = "${GPU%.*}" ] || { echo "rdna4-passthrough: $DN has devices other than ${GPU%.*}.*" >&2; exit 1; }
	echo on > "$D/power/control"
	echo 1 > "$B/reset_subordinate"
	setpci -s "$GPU" COMMAND=0002:0002
	state=$(python3 - "$GPU" <<'PY'
import mmap, os, struct, sys
f = os.open(f"/sys/bus/pci/devices/{sys.argv[1]}/resource5", os.O_RDONLY | os.O_SYNC)
m = mmap.mmap(f, 0x80000, mmap.MAP_SHARED, mmap.PROT_READ)
rd = lambda dw: struct.unpack_from("<I", m, (0x16000 + dw) * 4)[0]   # MP0 C2PMSG_n
boot, sos = rd(0x63), rd(0x91)
print("bootloader 0x%08x sOS 0x%08x: %s" % (boot, sos, "unreadable" if sos == 0xffffffff else "sOS ALIVE" if sos else "sOS not running"))
PY
)
	echo auto > "$D/power/control"
	say "$state"
	case "$state" in *"sOS not running"*) ;; *) echo "rdna4-passthrough: the card is not cold; refusing" >&2; exit 1 ;; esac
	;;
*) echo "usage: $0 amdgpucycle|smallbar|coldreset <gpu>" >&2; exit 1 ;;
esac
