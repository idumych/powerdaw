#!/bin/sh
# powerdaw-diagnose — writes a text file to the Desktop with what is needed to find out why
# PowerDAW doesn't sound, record or keep up on this computer.
#
#   powerdaw-diagnose              everything, with a sound test of about 40 seconds
#   powerdaw-diagnose --no-sound   without the sound test
#
# It sends nothing anywhere, and changes no settings. Every step has a time limit, and a
# step that fails leaves a line in the file.
LIB="${POWERDAW_LIB:-@LIBDIR@}"
DATA="${POWERDAW_DATA:-@DATADIR@}"

sound=yes
case ${1:-} in
	"") ;;
	--no-sound) sound=no ;;
	*) sed -n '2,9s/^# \{0,1\}//p' "$0"; exit 1 ;;
esac

desk=$(finddir B_DESKTOP_DIRECTORY 2>/dev/null) || desk=$HOME/Desktop
[ -d "$desk" ] || desk=$HOME
out="$desk/PowerDAW diagnosis $(date +%Y-%m-%d-%H%M%S).txt"
tmp=$(mktemp -d /tmp/powerdaw-diagnose.XXXXXX) || exit 1
child=
keep= # what lines of the output go into the file: a grep pattern, empty for all
trap '[ -n "$child" ] && kill -9 $child 2>/dev/null; rm -rf "$tmp"' EXIT
trap 'exit 1' HUP INT TERM

# limit SECONDS COMMAND… — runs it and adds what it prints to the file. A command that a
# driver holds in the kernel can't even be killed: then this goes on without it.
limit () {
	seconds=$1
	shift
	"$@" > "$tmp/part" 2>&1 < /dev/null &
	child=$!
	n=0
	while kill -0 $child 2>/dev/null; do
		if [ $n -ge $seconds ]; then
			kill -9 $child 2>/dev/null
			sleep 1
			kill -0 $child 2>/dev/null || wait $child 2>/dev/null
			echo "PROBLEM: \"${1##*/}\" was stopped after $seconds seconds" >> "$tmp/part"
			break
		fi
		sleep 1
		n=$((n + 1))
	done
	child=
	grep -aE "$keep" "$tmp/part" | private >> "$out"
}

# folders and files of the user, and serial numbers, stay out
private () {
	# paths outside the system hold names of files and folders: blank them, and what follows,
	# as names can have any character. The three places of the system lose their / first, to
	# be left alone.
	sed -e 's/\x1b\[[0-9;]*m//g' -e '/Serial Number/d' -e 's|/boot/home/config/non-packaged|<non-packaged>|g' \
	    -e 's|/boot/system|\x01boot/system|g' -e 's|/dev/|\x01dev/|g' -e 's|/packages/|\x01packages/|g' \
	    -e 's#file:///.*#<a path>#' -e 's#\(^\|[^A-Za-z0-9_.>/\x01]\)/[A-Za-z0-9_].*#\1<a path>#' -e 's|\x01|/|g'
}

title () {
	echo "$1"
	printf '\n==== %s ====\n\n' "$1" >> "$out"
}

{
	echo "PowerDAW diagnosis, $(date)"
	echo
	echo "This file stays on this computer until you give it to someone. It holds: the versions of"
	echo "the system and of PowerDAW, the processor and memory, sound cards and USB sound and MIDI"
	echo "devices with their settings, the lines about sound in the system log, PowerDAW's crash"
	echo "reports, and the figures of a sound test. It holds no recordings, no serial numbers and"
	echo "nothing about the network. Names of files and folders are blanked out, but a message can"
	echo "name a track or a session."
} > "$out" || { echo "Can't write to $desk" >&2; exit 1; }

title "System"
limit 5 uname -srvm
limit 5 uptime
limit 5 sh -c 'ls /boot/system/packages "$HOME/config/packages" 2>/dev/null | grep -E "^(haiku|renku|powerdaw|ffmpeg|generaluser|fluid)[^/]*hpkg$"'
limit 5 sh -c "sysinfo -cpu | head -1"
limit 5 sysinfo -mem
limit 5 sh -c 'df -h /boot | grep -E "File System|Free Blocks|Total Blocks"'

title "Sound hardware"
limit 10 sh -c 'listdev | awk "BEGIN { RS = \"\"; ORS = \"\n\n\" } /[Aa]udio|[Mm]ultimedia/"'
# USB devices with an audio interface (class 1): interfaces, microphones, MIDI keyboards
limit 10 sh -c 'listusb -v | awk "function show() { if (audio) printf \"%s\", text; text = \"\"; audio = 0 }
	/^\[Device/ { show() } { text = text \$0 \"\n\" } /Class \.+ 0x01/ { audio = 1 } END { show() }"'
limit 5 sh -c 'echo "Driver devices:"; find /dev/audio /dev/midi -type c 2>/dev/null; find /dev/audio /dev/midi ! -type d 2>/dev/null | sort -u'

title "Media Kit and MIDI"
limit 30 "$LIB/powerdaw-mediainfo"

running=no
ps | grep -q "/PowerDA[W]" && running=yes
title "Sound test"
if [ $sound = no ]; then
	echo "left out (--no-sound)" >> "$out"
elif [ $running = yes ]; then
	echo "left out: PowerDAW was running. Quit it and run powerdaw-diagnose again for this part." | tee -a "$out"
else
	if [ -t 0 ]; then
		echo "  It records for 7 seconds, then plays four short chirps and records them."
		echo "  Turn the volume down first. To measure the delay, put the microphone next"
		echo "  to the speaker, or connect the output to the input with a cable."
		printf "  Press Return to start. "
		read -r answer
	fi
	keep='^CHECK|^\[|^Error|PROBLEM'
	limit 120 ardour9-lua "$DATA/powerdaw/audiocheck.lua" "$tmp/check"
	keep=
fi

title "System log"
limit 10 sh -c 'cat /var/log/syslog.1 /var/log/syslog 2>/dev/null | grep -a "PowerDAW" | grep -avE "sshd|AUTH|encoder is not available" | tail -80'
echo "
Since the last start of the computer:" >> "$out"
# the kernel starts its part with a "Welcome to kernel debugger output!"
limit 10 sh -c 'cat /var/log/syslog.1 /var/log/syslog 2>/dev/null | awk "/Welcome to kernel debugger/ { n = 0 }
	/media_|multi_audio|[Aa]udio|[^a-z]hda|auich|auvia|echo3g|emuxki|es1370|ice1712|usb_midi|midi_server/ && !/sshd|AUTH|PowerDAW/ { line[n++] = \$0 }
	END { for (i = 0; i < n; ++i) if (i < 200 || i >= n - 100) print line[i] }"'

title "Crash reports"
found=no
for team in PowerDAW luasession media_server media_addon_server midi_server; do
	ls -t "$desk/$team-"*.report 2>/dev/null | head -2 | while read -r f; do
		echo "--- ${f##*/}" >> "$out"
		# the threads and their call stacks, not the disassembly and memory
		limit 5 awk '/^(Areas|Semaphores|Loaded Images|Team Message)/ { exit } /Disassembly:|Frame memory:|Variables:|Registers:/ { skip = 1; next }
			/^\t\t0x|^\tthread|^$/ { skip = 0 } !skip && n++ < 400' "$f"
	done
	ls "$desk/$team-"*.report > /dev/null 2>&1 && found=yes
done
[ $found = yes ] || echo "none on the Desktop" >> "$out"

echo
grep -a "PROBLEM" "$out" | sed 's/^CHECK //' | sort -u
echo "Written to: $out"
echo "Read it before you give it to anyone. Nothing was sent."
