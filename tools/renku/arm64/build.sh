#!/bin/sh
# build.sh — cross-builds powerdaw-<version>-<revision>-arm64.hpkg for Renku OS on Linux:
#
#   sh tools/renku/arm64/deps.sh      (once: the sysroot and the libraries)
#   sh tools/renku/arm64/build.sh
#
# Runs powerdaw/tools/build-hpkg.sh as on Renku, with the sysroot at /boot/system, stand-ins
# for the few Renku commands it calls, and a Python that says it runs on Haiku, so waf and the
# wscripts take their Haiku branches. The libraries deps.sh built go into the package next to
# PowerDAW, with their licences.
set -eu
. "$(dirname "$0")/env.sh"
ROOT=$(cd "$(dirname "$0")/../../.." && pwd)
rm -f "$W/bin/git"
[ -f "$DEPS/.done/cairo" ] || { echo "build: run tools/renku/arm64/deps.sh first" >&2; exit 1; }

cat > "$W/bin/getarch" <<'END'
#!/bin/sh
echo arm64
END
cat > "$W/bin/strip" <<END
#!/bin/sh
exec $STRIP "\$@"
END
cat > "$W/bin/mimeset" <<END
#!/bin/sh
exec "$TOOLS/bin/mimeset" --mimedb /boot/system/data/mime_db "\$@"
END
# "catattr -d SYS:PACKAGE file", from the packages the sysroot was made of
cat > "$W/bin/catattr" <<END
#!/bin/sh
for p in "$TOOLS"/packages/*-arm64.hpkg "$W"/packages/*-arm64.hpkg; do
	case \$p in *_devel-*) continue ;; esac
	if package list -p "\$p" | grep -qxF "lib/\${3##*/}"; then
		basename "\$p"
		exit
	fi
done
exit 1
END
chmod +x "$W"/bin/*
mkdir -p "$W/python"
cat > "$W/python/sitecustomize.py" <<'END'
import platform, sys
sys.platform = 'haiku1'
platform.uname = lambda: ('Haiku', 'renku', '1', 'cross', 'arm64')
END
export PYTHONPATH="$W/python" PYTHONDONTWRITEBYTECODE=1

# The bundled libraries under their sonames, and their licences
export BUNDLE="$W/bundle"
docs=$BUNDLE/documentation/packages/powerdaw/libraries
rm -rf "$BUNDLE"; mkdir -p "$BUNDLE/lib/ardour9" "$docs"
for f in "$DEPS"/lib/*.so.*; do
	name=$(readelf -d "$f" | sed -n 's/.*(SONAME).*\[\(.*\)\]/\1/p')
	case $name in "${f##*/}") ;; *) continue ;; esac
	case $name in *generate_extra_defs*) continue ;; esac
	cp -L "$f" "$BUNDLE/lib/ardour9/"
done
for d in "$W"/build/*/; do
	name=$(basename "$d")
	for f in "$d"COPYING* "$d"LICENSE* "$d"LICENCE*; do
		[ ! -f "$f" ] || cp "$f" "$docs/$name-${f##*/}"
	done
done
export BUNDLE_LICENSES='
	"GNU GPL v3"
	"GNU LGPL v2.1"
	"MPL v1.1"
	"MIT"
	"BSD (2-clause)"
	"ISC"'

# Ardour takes its version from "git describe HEAD", which needs the upstream tags; and in a
# git worktree it wants the file it writes from that to exist already
revision=9.12-renku-$(git -C "$ROOT" rev-parse --short HEAD)
cat > "$W/bin/git" <<END
#!/bin/sh
[ "\$1" != describe ] || { echo $revision; exit; }
exec $(command -v git) "\$@"
END
chmod +x "$W/bin/git"
printf '#include "ardour/revision.h"\nnamespace ARDOUR { const char* revision = "%s"; const char* date = "%s"; }\n' \
	"$revision" "$(git -C "$ROOT" log -1 --format=%cs)" > "$ROOT/libs/ardour/revision.cc"

export CXXFLAGS="-I$DEPS/include" CFLAGS="-I$DEPS/include"
export LINKFLAGS="-L$DEPS/lib" JOBS
export CONFIGURE_ARGS=--dist-target=aarch64 # NEON
sh "$ROOT/powerdaw/tools/build-hpkg.sh"

# Nothing in it may tell whose computer it was built on
if grep -rlaF "$HOME/" "$ROOT/build/hpkg"; then
	echo "build: the files above contain $HOME: don't publish this package" >&2
	exit 1
fi
