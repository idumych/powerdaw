# Sourced by deps.sh and build.sh: the arm64 cross build's folders, compiler wrappers and helpers.
#
#   HAIKU_CROSS_DIR   toolchain, host tools and sysroot made by beos-app-platforms'
#                     make-sysroot.sh (default ~/.cache/haiku-cross/arm64); only read
#   POWERDAW_ARM64    everything these scripts make outside the tree (default
#                     ~/.cache/powerdaw-arm64): sources, a sysroot of our own, the libraries
TOOLS=$(cd "${HAIKU_CROSS_DIR:-$HOME/.cache/haiku-cross/arm64}" && pwd)
W=${POWERDAW_ARM64:-$HOME/.cache/powerdaw-arm64}
mkdir -p "$W/src" "$W/build" "$W/tmp" "$W/bin"
W=$(cd "$W" && pwd)
SYSROOT=$W/sysroot
DEPS=$W/deps
JOBS=${JOBS:-16}
TARGET=aarch64-unknown-haiku
export TMPDIR=$W/tmp

# Haiku's host tools keep file attributes in a folder compiled into them: put a copy of ours
# over it, so that the shared toolchain stays as it is. The sysroot goes where Renku has it.
if [ -z "${POWERDAW_ARM64_INSIDE:-}" ]; then
	[ -d "$W/attributes" ] || cp --reflink=auto -a "$TOOLS/generated/attributes" "$W/attributes"
	mkdir -p "$SYSROOT"
	POWERDAW_ARM64_INSIDE=1 exec bwrap --dev-bind / / --bind "$W/attributes" "$TOOLS/generated/attributes" \
		--tmpfs /boot --bind "$SYSROOT" /boot/system sh "$0" "$@"
fi

# The compiler with the sysroot's headers and libraries, in the native compiler's order: kit
# and C library headers after the C++ ones; bsd before posix, whose features.h is empty. The
# only runtime path is ours, not the build folders libtool and others add: the bundled
# libraries are next to PowerDAW in lib/ardour9, one or two folders above the plugins. The
# toolchain has only a static libgcc: with a copy of its unwinder in each library, exceptions
# don't get from one to another, so libgcc_s comes first. -S: its debug information names the
# folder it was built in.
headers="" h=$SYSROOT/develop/headers
if [ -d "$h" ]; then
	for d in $(find "$h/os" -mindepth 1 -type d | sort) "$h/os" "$h/be_apps/Tracker" \
		"$h/bsd" "$h/gnu" "$h/posix" "$h"; do headers="$headers -idirafter $d"; done
fi
for tool in gcc g++; do
	cat > "$W/bin/$TARGET-$tool" <<-END
		#!/bin/sh
		for a; do
			shift
			case \$a in -Wl,-rpath | -Wl,-rpath,* | -Wl,/*) ;; *) set -- "\$@" "\$a" ;; esac
		done
		exec "$TOOLS/generated/cross-tools-arm64/bin/$TARGET-$tool" --sysroot="$SYSROOT" "\$@" $headers \\
			-ffile-prefix-map="$HOME/"= -ffile-prefix-map="$W/"= -B"$SYSROOT/develop/lib" -L"$SYSROOT/develop/lib" -L"$SYSROOT/lib" \\
			-Wl,-rpath-link="$DEPS/lib:$SYSROOT/lib" '-Wl,-rpath,\$ORIGIN:\$ORIGIN/..:\$ORIGIN/../..' \\
			-Wl,-S -Wl,--push-state,--as-needed -lgcc_s -Wl,--pop-state
	END
	chmod +x "$W/bin/$TARGET-$tool"
done
export PATH="$W/bin:$TOOLS/generated/cross-tools-arm64/bin:$TOOLS/bin:$PATH"
export CC=$TARGET-gcc CXX=$TARGET-g++ AR=$TARGET-ar RANLIB=$TARGET-ranlib STRIP=$TARGET-strip
export PKG_CONFIG_LIBDIR="$DEPS/lib/pkgconfig:$DEPS/develop/lib/pkgconfig:$SYSROOT/develop/lib/pkgconfig"
unset PKG_CONFIG_PATH PKG_CONFIG_SYSROOT_DIR
unset LDFLAGS CFLAGS CXXFLAGS CPPFLAGS LIBS
