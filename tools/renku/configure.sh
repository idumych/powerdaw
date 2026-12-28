#!/bin/sh
# Configure Ardour on Renku OS (x86_64): engine, libraries and headless tools only.
# Two HaikuPorts .pc files need fixing first (copies in build/pc-fix, first on
# PKG_CONFIG_PATH): lrdf.pc points at a raptor package version that isn't installed,
# and vamp-hostsdk.pc links -ldl, which Haiku doesn't have (dlopen is in libroot).
set -e
cd "$(dirname "$0")/../.."
fix=build/pc-fix
mkdir -p "$fix"
sed 's|/packages/raptor-[^ ]*/develop/headers/raptor2|/boot/system/develop/headers/raptor2|; s|-L/packages/raptor-[^ ]*/lib||' \
	"$(pkg-config --variable=pcfiledir lrdf)/lrdf.pc" > "$fix/lrdf.pc"
sed 's/ -ldl//' "$(pkg-config --variable=pcfiledir vamp-hostsdk)/vamp-hostsdk.pc" > "$fix/vamp-hostsdk.pc"
PKG_CONFIG_PATH="$PWD/$fix${PKG_CONFIG_PATH:+:$PKG_CONFIG_PATH}" exec python3 ./waf configure \
	--no-gui --with-backends="${BACKENDS:-dummy,mediakit}" --no-nls --no-lxvst --no-vst3 --no-phone-home \
	--prefix=/boot/home/config/non-packaged "$@"
