#!/bin/sh
# build-hpkg.sh — builds powerdaw-<version>-<revision>-<arch>.hpkg natively on Renku OS:
#
#   sh powerdaw/tools/build-hpkg.sh        (from the tree's root)
#
# (For arm64, tools/renku/arm64/build.sh runs it on Linux.)
#
# Configures Ardour's engine and PowerDAW (optimized) for /boot/system, installs them into
# a staging tree, adds the Deskbar entry and docs, and packs it. The requires are worked out
# from the binaries: every library they need that isn't in the package is looked up in
# /boot/system/lib, and the package it came from (its SYS:PACKAGE attribute) is required.
# It reconfigures build/: run tools/renku/configure.sh again for a development build.
set -eu
cd "$(dirname "$0")/../.."
ROOT=$PWD
VERSION=0.2.1
REVISION=1
ARCH=$(getarch)
OUT="$ROOT/powerdaw-$VERSION-$REVISION-$ARCH.hpkg"
STAGE="$ROOT/build/hpkg-stage"
PKG="$ROOT/build/hpkg"
rm -rf "$STAGE" "$PKG" "$OUT"

# 1. Build and install into the staging tree
BACKENDS=dummy,mediakit sh tools/renku/configure.sh --optimize \
	--prefix=/boot/system --bindir=/boot/system/bin --libdir=/boot/system/lib \
	--datadir=/boot/system/data --configdir=/boot/system/settings ${CONFIGURE_ARGS:-}
sed "s|$HOME/||g" libs/ardour/config_text.cc > "$ROOT/build/config_text" # the flags it reports
cat "$ROOT/build/config_text" > libs/ardour/config_text.cc
python3 ./waf -j"${JOBS:-8}"
python3 ./waf install --destdir="$STAGE"
mv "$STAGE/boot/system" "$PKG"
[ -z "${BUNDLE:-}" ] || cp -R "$BUNDLE/." "$PKG/" # tools/renku/arm64/build.sh: libraries Renku doesn't package

# 2. Strip the libraries (not PowerDAW: its resources sit after the ELF data), set the
#    app's attributes, add the Deskbar entry and the docs
find "$PKG" -name '*.so*' -type f -exec strip --strip-unneeded {} +
APP=lib/ardour9/PowerDAW
mimeset -f "$PKG/$APP"
mkdir -p "$PKG/apps" "$PKG/data/deskbar/menu/Applications" "$PKG/documentation/packages/powerdaw"
ln -s "../$APP" "$PKG/apps/PowerDAW"
ln -s "../../../../$APP" "$PKG/data/deskbar/menu/Applications/PowerDAW"
cp powerdaw/README.md powerdaw/tests/hardware.md "$PKG/documentation/packages/powerdaw/"
cp COPYING "$PKG/documentation/packages/powerdaw/"

# 3. Requires: the packages that provide the libraries the binaries need
own=$(find "$PKG" -name '*.so*' -exec basename {} \; | sort -u)
needed=$(find "$PKG" -type f \( -name '*.so*' -o -perm -u+x \) -exec readelf -d {} \; 2>/dev/null \
	| sed -n 's/.*(NEEDED).*\[\(.*\)\]/\1/p' | sort -u)
reqs=""
for lib in $needed; do
	echo "$own" | grep -qxF "$lib" && continue
	f=/boot/system/lib/$lib
	[ -e "$f" ] || { echo "build-hpkg: $lib isn't in /boot/system/lib" >&2; exit 1; }
	p=$(catattr -d SYS:PACKAGE "$f" 2>/dev/null) || { echo "build-hpkg: no package owns $lib" >&2; exit 1; }
	p=${p%%-*}
	[ "$p" = haiku ] || reqs="$reqs $p"
done
reqs=$(echo $reqs | tr ' ' '\n' | sort -u)

# 4. .PackageInfo
{
	cat <<EOF
name			powerdaw
version			$VERSION-$REVISION
architecture	$ARCH
summary			"A digital audio workstation for Renku OS, built on Ardour"
description		"PowerDAW records, edits and mixes audio with Ardour's engine and a native \
interface. It plays and records through the Media Kit, so it can be routed in Cortex. \
PowerDAW is not affiliated with or endorsed by the Ardour project."
packager		"PowerDAW authors"
vendor			"PowerDAW"
copyrights		{
	"2026 the PowerDAW authors"
	"1999-2026 Paul Davis and the Ardour developers"
}
licenses		{
	"GNU GPL v2"${BUNDLE_LICENSES:-}
}
provides		{
	powerdaw = $VERSION
	app:PowerDAW = $VERSION
	cmd:powerdaw
	cmd:powerdaw_diagnose
}
requires		{
	haiku >= r1~beta6
EOF
	for r in $reqs; do printf '\t%s\n' "$r"; done
	echo "}"
} > "$PKG/.PackageInfo"

# 5. Pack
# Nothing in it may tell whose computer it was cross-built on
if [ -n "${BUNDLE:-}" ] && grep -rlaF "$HOME/" "$PKG"; then
	echo "build-hpkg: the files above contain $HOME" >&2
	exit 1
fi
package create -C "$PKG" "$OUT"
package list -i "$OUT" | sed -n '1,/^$/p' | head -60
ls -l "$OUT"
