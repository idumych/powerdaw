#!/bin/sh
# deps.sh — what PowerDAW needs to be cross-built for Renku OS arm64 on Linux:
#
#   sh tools/renku/arm64/deps.sh      then      sh tools/renku/arm64/build.sh
#
# A copy of the toolchain's sysroot with packages from Renku's arm64 ports added, and the
# libraries those don't have, built as shared libraries from HaikuPorts' versions and patches.
# build.sh ships these inside the package. Needs bwrap, meson, ninja, autoconf, automake,
# libtool, pkg-config and cmake (or uvx). A library that is built already is left alone:
# remove $POWERDAW_ARM64/deps to start again.
set -eu
. "$(dirname "$0")/env.sh"
PORTS=https://renkuos.freemyip.com/repo/renkuosports/arm64
HP=https://raw.githubusercontent.com/haikuports/haikuports/master
command -v cmake > /dev/null || cmake() { uvx --from cmake cmake "$@"; }

# ── Sysroot ──
if [ ! -f "$SYSROOT/.powerdaw" ]; then
	echo "== sysroot"
	find "$SYSROOT" -mindepth 1 -delete
	cp --reflink=auto -a "$TOOLS/sysroot/." "$SYSROOT/"
	list=$(curl -fsSL "$PORTS/")
	mkdir -p "$W/packages"
	for p in glib2 glib2_devel libffi libffi_devel libpcre2 libpcre2_devel gettext_libintl \
		gettext_libintl_devel libiconv libiconv_devel libxml2 libxml2_devel curl curl_devel \
		openssl3 openssl3_devel nghttp2 brotli zstd zstd_devel libssh2 libpsl libidn libunistring \
		libsndfile libsndfile_devel flac flac_devel libogg libogg_devel libvorbis libvorbis_devel \
		opus opus_devel mpg123 mpg123_devel lame lame_devel zlib_devel xz_utils xz_utils_devel bzip2 bzip2_devel lz4 lz4_devel \
		readline readline_devel ncurses6 ncurses6_devel; do
		f=$(echo "$list" | grep -oE "packages/$p-[0-9][^-/\"]*-[0-9]+-arm64\.hpkg" | sort -uV | tail -1)
		[ -n "$f" ] || { echo "deps: no $p in $PORTS" >&2; exit 1; }
		[ -s "$W/$f" ] || curl -fsSL -o "$W/$f" "$PORTS/$f"
		package extract -C "$SYSROOT" "$W/$f"
	done
	# they name the folder their package is mounted in on Renku
	sed -i "s|/packages/[^/ ]*/\.self|$SYSROOT|g; s|/packages/[^/ ]*/develop|$SYSROOT/develop|g; s|=/boot/system|=$SYSROOT|g" \
		"$SYSROOT"/develop/lib/pkgconfig/*.pc
	touch "$SYSROOT/.powerdaw"
	exec sh "$0" # the compiler wrappers list the sysroot's header folders
fi

# ── Helpers ──
fetch() { # dir url sha256 [patchset, in haikuports]: unpacked and patched in build/dir
	f=$W/src/$1-${2##*/}
	[ -s "$f" ] || curl -fsSL -o "$f" "$2"
	echo "$3  $f" | sha256sum -c --quiet
	rm -rf "$W/build/$1"; mkdir -p "$W/build/$1"
	tar xf "$f" -C "$W/build/$1" --strip-components=1
	if [ -n "${4:-}" ]; then
		[ -s "$W/src/${4##*/}" ] || curl -fsSL -o "$W/src/${4##*/}" "$HP/$4"
		patch -d "$W/build/$1" -p1 -s < "$W/src/${4##*/}"
	fi
}
lib() { # name: false when it is built already
	[ ! -f "$DEPS/.done/$1" ] || return 1
	echo "== $1"
}
quiet() { # name command...: its output goes to a log
	n=$1; shift
	"$@" > "$W/build/$n.log" 2>&1 || { tail -40 "$W/build/$n.log"; echo "deps: $n failed, see $W/build/$n.log" >&2; exit 1; }
}
finish() { mkdir -p "$DEPS/.done"; touch "$DEPS/.done/$1"; }
autotools() { # dir [configure options...]
	d=$1; shift
	cd "$W/build/$d"
	quiet "$d-configure" ./configure --host=$TARGET --prefix="$DEPS" --disable-static --enable-shared "$@"
	quiet "$d-make" make -j"$JOBS"
	quiet "$d-install" make install
	finish "$d"
}
meson_lib() { # dir [options...]
	d=$1; shift
	cd "$W/build/$d"
	quiet "$d-setup" meson setup _build --cross-file "$W/build/cross.ini" --prefix="$DEPS" --libdir=lib \
		--buildtype=release --wrap-mode=nofallback "$@"
	quiet "$d-make" ninja -j"$JOBS" -C _build install
	finish "$d"
}
cmake_lib() { # dir [options...]
	d=$1; shift
	cd "$W/build/$d"
	quiet "$d-setup" cmake -B _build -S . -DCMAKE_SYSTEM_NAME=Haiku -DCMAKE_SYSTEM_PROCESSOR=aarch64 \
		-DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX="$DEPS" -DCMAKE_INSTALL_LIBDIR=lib \
		-DCMAKE_INSTALL_INCLUDEDIR=include -DCMAKE_SKIP_RPATH=ON -DBUILD_SHARED_LIBS=ON \
		-DCMAKE_POLICY_VERSION_MINIMUM=3.5 -DCMAKE_FIND_ROOT_PATH="$DEPS;$SYSROOT" \
		-DCMAKE_FIND_ROOT_PATH_MODE_PROGRAM=NEVER "$@"
	quiet "$d-make" cmake --build _build -j"$JOBS"
	quiet "$d-install" cmake --install _build
	finish "$d"
}
cat > "$W/build/cross.ini" <<END
[binaries]
c = '$W/bin/$CC'
cpp = '$W/bin/$CXX'
ar = '$AR'
strip = '$STRIP'
pkg-config = 'pkg-config'
[host_machine]
system = 'haiku'
cpu_family = 'aarch64'
cpu = 'aarch64'
endian = 'little'
END

# ── Libraries ──
if lib boost; then # headers only
	fetch boost https://archives.boost.io/release/1.90.0/source/boost_1_90_0.tar.bz2 \
		49551aff3b22cbc5c5a9ed3dbc92f0e23ea50a0f7325b0d198b705e8ee3fc305 \
		dev-libs/boost/patches/boost1.90-1.90.0.patchset
	mkdir -p "$DEPS/include"
	cp -r "$W/build/boost/boost" "$DEPS/include/"
	rm -rf "$W/build/boost"
	finish boost
fi
if lib sigc; then
	fetch sigc https://download.gnome.org/sources/libsigc++/2.9/libsigc++-2.9.3.tar.xz \
		0bf9b301ad6198c550986c51150a646df198e8d1d235270c16486b0dda30097f
	autotools sigc --disable-documentation
fi
if lib glibmm; then
	fetch glibmm https://download.gnome.org/sources/glibmm/2.66/glibmm-2.66.10.tar.xz \
		2b61780203aed98e701d3ea57c8f353e7c8ada9706a79be782f6c5153dd035c0
	CFLAGS=-D_BSD_SOURCE LDFLAGS="-lbsd -lgnu -lnetwork" \
		meson_lib glibmm -Dmaintainer-mode=false -Dbuild-documentation=false -Dbuild-examples=false
fi
if lib samplerate; then
	fetch samplerate https://github.com/libsndfile/libsamplerate/releases/download/0.2.2/libsamplerate-0.2.2.tar.xz \
		3258da280511d24b49d6b08615bbe824d0cacc9842b0e4caf11c52cf2b043893
	autotools samplerate --disable-fftw --disable-sndfile --disable-alsa
fi
for precision in double single; do # rubberband uses both
	lib fftw-$precision || continue
	fetch fftw-$precision https://www.fftw.org/fftw-3.3.10.tar.gz \
		56c932549852cddcfafdab3820b0200c7742675be92179e59e6215b340e26467
	[ $precision = single ] && opt="--enable-single --enable-neon" || opt=
	autotools fftw-$precision --enable-threads --disable-fortran --disable-doc $opt
done
if lib vamp; then
	fetch vamp https://deb.debian.org/debian/pool/main/v/vamp-plugin-sdk/vamp-plugin-sdk_2.10.0.orig.tar.gz \
		aeaf3762a44b148cebb10cde82f577317ffc9df2720e5445c3df85f3739ff75f
	cd "$W/build/vamp"
	quiet vamp-configure ./configure --host=$TARGET --prefix="$DEPS"
	quiet vamp-make make -j"$JOBS" sdk
	quiet vamp-install make install
	finish vamp
fi
if lib rubberband; then
	fetch rubberband https://breakfastquay.com/files/releases/rubberband-1.8.2.tar.bz2 \
		86bed06b7115b64441d32ae53634fcc0539a50b9b648ef87443f936782f6c3ca \
		media-libs/rubberband/patches/rubberband-1.8.2.patchset
	cd "$W/build/rubberband"
	quiet rubberband-autoreconf autoreconf -fi
	quiet rubberband-configure ./configure --host=$TARGET --prefix="$DEPS"
	mkdir -p lib "$DEPS/include/rubberband"
	quiet rubberband-make make -j"$JOBS" dynamic
	# "make install" wants the program and the plugins too
	cp rubberband/*.h "$DEPS/include/rubberband/"
	cp lib/librubberband.so "$DEPS/lib/librubberband.so.2"
	ln -sf librubberband.so.2 "$DEPS/lib/librubberband.so"
	sed "s,%PREFIX%,$DEPS," rubberband.pc.in > "$DEPS/lib/pkgconfig/rubberband.pc"
	finish rubberband
fi
if lib lo; then
	fetch lo https://downloads.sourceforge.net/liblo/liblo-0.31.tar.gz \
		2b4f446e1220dcd624ecd8405248b08b7601e9a0d87a0b94730c2907dbccc750 \
		media-libs/liblo/patches/liblo-0.31.patchset
	CPPFLAGS=-D_BSD_SOURCE LIBS=-lnetwork autotools lo --disable-tools --disable-examples --disable-tests
fi
if lib zix; then
	fetch zix https://github.com/drobilla/zix/archive/refs/tags/v0.8.2.tar.gz \
		9b92244d475cf695d19b643d509791288ba826734202ca53bbe6aa457810cee5 \
		dev-libs/zix/patches/zix-0.8.2.patchset
	LDFLAGS=-lnetwork meson_lib zix -Dposix=enabled -Dtests=disabled -Dbenchmarks=disabled -Ddocs=disabled
fi
if lib lv2; then
	fetch lv2 https://lv2plug.in/spec/lv2-1.18.10.tar.xz \
		78c51bcf21b54e58bb6329accbb4dae03b2ed79b520f9a01e734bd9de530953f
	meson_lib lv2 -Ddocs=disabled -Dplugins=disabled -Dtests=disabled
fi
if lib serd; then
	fetch serd https://download.drobilla.net/serd-0.32.10.tar.xz \
		b0e93b49e52f01a049475b7886ef140407115a32d3b1e5dc5f95141c88275d1c
	meson_lib serd -Ddocs=disabled -Dtests=disabled -Dtools=disabled
fi
if lib sord; then
	fetch sord https://download.drobilla.net/sord-0.16.22.tar.xz \
		bb23b34b216579136795d518cffa73d91cf205594ce9accebfd408afb839173f
	meson_lib sord -Ddocs=disabled -Dtests=disabled -Dtools=disabled
fi
if lib sratom; then
	fetch sratom https://download.drobilla.net/sratom-0.6.22.tar.xz \
		0209b7d0f22c96abb416722ed735b0933be47931ecff4aa4b26ded7760b4f252
	meson_lib sratom -Ddocs=disabled -Dtests=disabled
fi
if lib lilv; then
	fetch lilv https://download.drobilla.net/lilv-0.28.0.tar.xz \
		8dcb70adb5cf072335115a6b091f4113710bdc73abaadaa3f9e9c1e55957b149
	meson_lib lilv -Ddocs=disabled -Dtests=disabled -Dtools=disabled -Dbindings_py=disabled
fi
if lib raptor; then
	fetch raptor https://download.librdf.org/source/raptor2-2.0.15.tar.gz \
		ada7f0ba54787b33485d090d3d2680533520cd4426d2f7fb4782dd4a6a1480ed \
		media-libs/raptor/patches/raptor-2.0.15.patchset
	CFLAGS="-O2 -std=gnu17 -Wno-error=int-conversion" autotools raptor --with-www=none
fi
if lib lrdf; then
	fetch lrdf https://github.com/swh/LRDF/archive/refs/tags/v0.6.1.tar.gz \
		d579417c477ac3635844cd1b94f273ee2529a8c3b6b21f9b09d15f462b89b1ef
	cd "$W/build/lrdf"
	find . -xtype l -exec rm {} +
	quiet lrdf-autoreconf autoreconf -fi
	autotools lrdf
fi
if lib aubio; then # its waf needs an old Python, and the library is plain C
	fetch aubio https://aubio.org/pub/aubio-0.4.9.tar.bz2 \
		d48282ae4dab83b3dc94c16cf011bcb63835c1c02b515490e1883049c3d1f3da
	cd "$W/build/aubio"
	defs="-DHAVE_STDLIB_H -DHAVE_STDIO_H -DHAVE_MATH_H -DHAVE_STRING_H -DHAVE_ERRNO_H -DHAVE_LIMITS_H
		-DHAVE_STDARG_H -DHAVE_C99_VARARGS_MACROS -DHAVE_MEMCPY_HACKS -DHAVE_FFTW3 -DHAVE_FFTW3F
		-DHAVE_WAVREAD -DHAVE_WAVWRITE"
	quiet aubio-make $CC -shared -fPIC -O2 $defs -Isrc -I"$DEPS/include" $(find src -name '*.c') \
		-Wl,-soname,libaubio.so.5 -o "$DEPS/lib/libaubio.so.5" -L"$DEPS/lib" -lfftw3f
	ln -sf libaubio.so.5 "$DEPS/lib/libaubio.so"
	mkdir -p "$DEPS/include/aubio"
	(cd src && find . -name '*.h' ! -name '*_priv.h' -exec cp --parents {} "$DEPS/include/aubio/" \;)
	printf 'prefix=%s\nName: aubio\nDescription: audio labelling\nVersion: 0.4.9\nLibs: -L${prefix}/lib -laubio\nCflags: -I${prefix}/include\n' \
		"$DEPS" > "$DEPS/lib/pkgconfig/aubio.pc"
	finish aubio
fi
if lib taglib; then
	fetch taglib https://taglib.github.io/releases/taglib-1.13.1.tar.gz \
		c8da2b10f1bfec2cd7dbfcd33f4a2338db0765d851a50583d410bacf055cfd0b
	cmake_lib taglib
fi
if lib archive; then
	fetch archive https://www.libarchive.org/downloads/libarchive-3.7.9.tar.gz \
		aa90732c5a6bdda52fda2ad468ac98d75be981c15dde263d7b5cf6af66fd009f
	CFLAGS="-O2 -D_BSD_SOURCE" LIBS=-lbsd autotools archive --disable-bsdtar --disable-bsdcat \
		--disable-bsdcpio --disable-bsdunzip --without-openssl --without-xml2 --without-expat --without-iconv
fi
if lib pixman; then
	fetch pixman https://cairographics.org/releases/pixman-0.46.4.tar.gz \
		d09c44ebc3bd5bee7021c79f922fe8fb2fb57f7320f55e97ff9914d2346a591c
	meson_lib pixman -Dtests=disabled -Ddemos=disabled -Dgtk=disabled -Dlibpng=disabled -Dopenmp=disabled
fi
if lib cairo; then # for the LV2 plugins' drawings: image surfaces are enough
	fetch cairo https://gitlab.freedesktop.org/cairo/cairo/-/archive/1.18.6/cairo-1.18.6.tar.bz2 \
		42b785e00ef97a687c9e32ad26dde55b4371215c0ee20b39cab63294a9fe8f0c \
		x11-libs/cairo/patches/cairo-1.18.6.patchset
	meson_lib cairo -Dtests=disabled -Dgtk_doc=false -Dfontconfig=disabled -Dfreetype=disabled -Dpng=disabled \
		-Dxlib=disabled -Dxcb=disabled -Dglib=disabled -Dzlib=disabled -Dspectre=disabled -Dsymbol-lookup=disabled
fi
echo "== done: $DEPS"
ls "$DEPS/lib" | grep '\.so\.[0-9]*$' | tr '\n' ' '; echo
