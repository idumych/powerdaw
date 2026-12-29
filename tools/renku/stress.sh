#!/bin/sh
# Stress test: tools/renku/stress.sh SESSION_FOLDER [FIRST_SEED [LAST_SEED]]
# Runs PowerDAW-stress (powerdaw/stress.cc has the settings; build it with
# `POWERDAW_STRESS=1 ./waf`) on a copy of the session for each seed. Prints a line per
# run; the logs, with every error of the engine and the change before it, stay in
# ~/stress-runs. The log of a run that crashed or hung ends with what each thread was doing.
from=$1
first=${2:-1}
last=${3:-$first}
tree=$(cd "$(dirname "$0")/../.." && pwd)
lib=$HOME/config/non-packaged/lib/ardour9
export LIBRARY_PATH="$lib:${LIBRARY_PATH:-%A/lib:$HOME/config/non-packaged/lib:$HOME/config/lib:/boot/system/non-packaged/lib:/boot/system/lib}"
# the tone that shows dropouts in captured sound
mkdir -p ~/.config/ardour9/scripts ~/stress-runs
cp "$tree/tools/renku/test_tone.lua" ~/.config/ardour9/scripts/
[ "$from" -ef ~/stress-session ] && { echo "~/stress-session is overwritten: give another folder" >&2; exit 1; }
for seed in $(seq $first $last); do
	rm -rf ~/stress-session
	cp -r "$from" ~/stress-session
	STRESS_SEED=$seed "$tree/build/powerdaw/PowerDAW-stress" ~/stress-session > ~/stress-runs/$seed.log 2>&1
	code=$?
	log=~/stress-runs/$seed.log
	# from addresses to functions and lines, for the binaries we have built
	for image in $(sed -n 's/^AT \(.*ardour.*\) 0x.*/\1/p' $log | sort -u); do
		offsets=$(sed -n "s|^AT $image ||p" $log | sort -u)
		addr2line -Cfpe "$image" $offsets | sed 's/([^)]*)//g; s/[|&\\]/ /g; s|/boot/.*/\.\./||' > $log.names
		echo $offsets | tr ' ' '\n' | paste -d '|' - $log.names | sed "s/^\(.*\)|\(.*\)$/s|^AT .*${image##*/} \1\$|    \2|/" > $log.sed
		sed -f $log.sed $log > $log.new && mv $log.new $log
	done
	rm -f $log.names $log.sed
	cp "$(ls -t ~/stress-session/*.ardour | head -n 1)" ~/stress-runs/$seed.ardour # there are snapshots
	grep "^STRESS DONE" $log || echo "STRESS FAILED seed $seed, exit code $code: $(grep "^STRESS [CH]" $log | tail -n 1)"
done
