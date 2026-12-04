#!/bin/zsh
# On the rig: the gfx timeline's four-phase run (docs/gpu-parallel-plan.md, run 1): idle 5 s, a glass window dragged 15 s, kitty
# scrolling 10 s, both at once 15 s; each phase read into ~/rdna4/gputimeline/<phase>.bin. Needs ~/rdna4/wmove.app and kitty.
mkdir -p ~/rdna4/gputimeline
cd ~/rdna4/gputimeline
S() { sudo -n /usr/sbin/sysctl "$@"; }
read_into() { S -b debug.rdna4_gputimeline_read > "$1"; ls -la "$1" | awk '{print $5, $9}'; }
S debug.rdna4_gputimeline=1
S -b debug.rdna4_gputimeline_read > /dev/null
sleep 5; read_into idle.bin
perl -e 'alarm 60; exec @ARGV' open -W -n --stdout $PWD/wmove1.log --stderr $PWD/wmove1.log ~/rdna4/wmove.app --args 15 glass
read_into drag.bin; tail -1 wmove1.log
open -n -a kitty --args sh -c 'while :; do ls -la /usr/bin; done'
sleep 3; S -b debug.rdna4_gputimeline_read > /dev/null
sleep 10; read_into kitty.bin
perl -e 'alarm 60; exec @ARGV' open -W -n --stdout $PWD/wmove2.log --stderr $PWD/wmove2.log ~/rdna4/wmove.app --args 15 glass
read_into both.bin; tail -1 wmove2.log
pkill -x kitty
S debug.rdna4_gputimeline=0
sudo -n /sbin/dmesg | grep -o -E "AMDRadeonRDNA4: [^\[]*(gputimeline|not finished|did not finish|wedged|fault)[^\[]*" | tail -8
