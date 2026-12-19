#!/bin/bash
# ns_restore-build-standard.sh - build ns_restore.so for an Anope installed in the STANDARD
# (upstream) layout, i.e. one you compiled yourself with ./Config or cmake:
#
#     <instdir>/bin  <instdir>/conf  <instdir>/data  <instdir>/lib/modules  <instdir>/logs
#
# Use this on any system where Anope was NOT installed from Debian's/Ubuntu's `anope` package
# (RHEL family, Fedora, openSUSE, Arch, Alpine, Gentoo, FreeBSD, or Debian/Ubuntu with a
# source-built Anope). If you run the stock Debian/Ubuntu package, use ns_restore-build.sh instead.
#
# Usage (as the user that owns the Anope install, normally NOT root):
#   ns_restore-build-standard.sh --instdir DIR --src ANOPE_SOURCE_DIR [--cpp FILE]
#   ns_restore-build-standard.sh --instdir DIR --version 2.0.17        [--cpp FILE]
#
#   --instdir DIR   where Anope is installed (the directory that contains bin/ conf/ lib/ ...)
#   --src DIR       the Anope source tree you built that install from. If DIR/build already holds
#                   your configured build it is reused, so the module is compiled with exactly the
#                   same settings as Anope itself (recommended).
#   --version X     no source tree handy: download Anope X from GitHub and build with default settings
#   --cpp FILE      the module source (default: ../src/ns_restore.cpp next to this script)
#   --moddir DIR    module directory, if it is not DIR/lib/modules
#   --cmake PATH    use this cmake instead of choosing one (see CMake version, below)
#   --no-fetch-cmake  never download a CMake
#
# The module is installed to <instdir>/lib/modules/ns_restore.so. Then restart Anope.
# The module source is also left in <src>/modules/third/, so a later full rebuild of Anope
# builds and installs ns_restore with it. (A plain `make install` of Anope DELETES lib/modules
# first, so a hand-copied ns_restore.so is lost on every Anope reinstall unless the source is
# in modules/third.)
#
# CMake version: the script reads the Anope version from the source tree and picks a suitable CMake.
#   Anope 2.0.x  needs CMake OLDER than 4.0 (upstream 2.0 uses CMake features that 4.x removed;
#                Debian/Ubuntu patch this in their own source packages, upstream tarballs are not patched).
#   Anope 2.1.x  works with any CMake (tested with 3.31 and 4.5).
# For 2.0.x it prefers a CMake older than 4.0 already on the machine (the one your build tree was
# configured with, cmake3, /opt/cmake*, a previously fetched copy). If it finds none, it downloads the
# official CMake 3.31.10 binary (Linux x86_64 / aarch64) from GitHub, checks its SHA-256 against a value
# built into this script, and keeps it in ~/.cache/ns_restore/cmake. It touches nothing else on the system.
#   --cmake PATH      use exactly this cmake
#   --no-fetch-cmake  never download; stop with instructions instead
#
# Needs: a C++ compiler, make, cmake, plus curl and tar for --version or the CMake download.

set -euo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
CPP="$HERE/../src/ns_restore.cpp"
INSTDIR=""; SRC=""; VERSION=""; MODDIR=""; CMAKE_OPT=""; FETCH=1

usage() { sed -n '2,42p' "$0"; }
die() { echo "ns_restore: $1" >&2; exit 1; }

while [ $# -gt 0 ]; do
	case "$1" in
		--instdir) [ $# -ge 2 ] || die "--instdir needs a value"; INSTDIR="$2"; shift ;;
		--src)     [ $# -ge 2 ] || die "--src needs a value"; SRC="$2"; shift ;;
		--version) [ $# -ge 2 ] || die "--version needs a value"; VERSION="$2"; shift ;;
		--cpp)     [ $# -ge 2 ] || die "--cpp needs a value"; CPP="$2"; shift ;;
		--moddir)  [ $# -ge 2 ] || die "--moddir needs a value"; MODDIR="$2"; shift ;;
		--cmake)   [ $# -ge 2 ] || die "--cmake needs a value"; CMAKE_OPT="$2"; shift ;;
		--no-fetch-cmake) FETCH=0 ;;
		-h|--help) usage; exit 0 ;;
		*) die "unknown option: $1 (try --help)" ;;
	esac
	shift
done

[ -f "$CPP" ] || die "cannot find ns_restore.cpp at $CPP (use --cpp)"
if [ -n "$SRC" ] && [ -n "$VERSION" ]; then die "use --src or --version, not both"; fi
if [ -z "$SRC" ] && [ -z "$VERSION" ]; then die "give --src (your Anope source tree) or --version (to download one)"; fi
[ -n "$MODDIR" ] || { [ -n "$INSTDIR" ] || die "give --instdir (or --moddir)"; MODDIR="$INSTDIR/lib/modules"; }
[ -d "$MODDIR" ] || die "$MODDIR does not exist. Is --instdir right, and is Anope installed there? (non-standard layout: use --moddir)"
[ -w "$MODDIR" ] || die "$MODDIR is not writable by $(id -un); run this as the user that owns the Anope install"
if [ "$(id -u)" = 0 ]; then
	echo "warning: running as root. Anope should run as an unprivileged user; the module will be chowned to match $MODDIR" >&2
fi
command -v make >/dev/null 2>&1 || die "make is not installed"
command -v c++ >/dev/null 2>&1 || command -v g++ >/dev/null 2>&1 || command -v clang++ >/dev/null 2>&1 || die "no C++ compiler found"

WORK="$(mktemp -d "${TMPDIR:-/tmp}/ns_restore-build.XXXXXX")"
trap 'rm -rf "$WORK"' EXIT

if [ -n "$VERSION" ]; then
	case "$VERSION" in *[!0-9A-Za-z._-]*|"") die "odd characters in --version" ;; esac
	command -v curl >/dev/null 2>&1 || die "curl is needed for --version"
	echo "== downloading Anope $VERSION"
	curl -fsSL -o "$WORK/anope.tar.gz" "https://github.com/anope/anope/archive/refs/tags/$VERSION.tar.gz" ||
		die "could not download Anope $VERSION from GitHub"
	tar -xzf "$WORK/anope.tar.gz" -C "$WORK"
	SRC="$(find "$WORK" -maxdepth 1 -mindepth 1 -type d | head -n1)"
fi

[ -d "$SRC/modules/third" ] || die "$SRC does not look like an Anope source tree (no modules/third)"
SRC="$(cd "$SRC" && pwd)"

VMAJ=""; VMIN=""
if [ -f "$SRC/src/version.sh" ]; then
	eval "$(sh -c ". '$SRC/src/version.sh'; echo \"VMAJ='\$VERSION_MAJOR' VMIN='\$VERSION_MINOR' VPATCH='\$VERSION_PATCH' VEXTRA='\$VERSION_EXTRA'\"" 2>/dev/null || true)"
	echo "== Anope source version: ${VMAJ:-?}.${VMIN:-?}.${VPATCH:-?}${VEXTRA:-}"
fi
# Anope before 2.1 cannot be configured by CMake 4.x or newer
NEED_OLD=0
case "${VMAJ:-}.${VMIN:-}" in 2.0|1.*) NEED_OLD=1 ;; esac

echo "== copying the module into $SRC/modules/third"
cp "$CPP" "$SRC/modules/third/ns_restore.cpp"

REUSE=0
if [ -f "$SRC/build/CMakeCache.txt" ] && [ -z "$VERSION" ]; then REUSE=1; BUILD="$SRC/build"; else BUILD="$WORK/build"; fi
[ "$REUSE" = 1 ] || [ -n "$INSTDIR" ] || die "--instdir is needed to configure a fresh build"

cmake_major() { "$1" --version 2>/dev/null | sed -n '1s/^[^0-9]*\([0-9][0-9]*\)\..*/\1/p'; }
cmake_label() { "$1" --version 2>/dev/null | sed -n '1s/^cmake version //p'; }

# ---- choose a cmake ----
CMAKE_CACHE="${XDG_CACHE_HOME:-${HOME:-/nonexistent}/.cache}/ns_restore/cmake"
CANDS=()
add_cand() { # path-or-name; skips duplicates and anything that is not runnable
	local p; p="$(command -v "$1" 2>/dev/null || true)"
	[ -n "$p" ] && [ -x "$p" ] || return 0
	p="$(readlink -f "$p" 2>/dev/null || echo "$p")"
	local c; for c in "${CANDS[@]:-}"; do [ "$c" = "$p" ] && return 0; done
	[ -n "$(cmake_major "$p")" ] && CANDS+=("$p")
	return 0
}
gather() {
	CANDS=()
	if [ -n "$CMAKE_OPT" ]; then add_cand "$CMAKE_OPT"; return; fi
	# the cmake your existing build tree was configured with is the best match by definition
	if [ "$REUSE" = 1 ]; then add_cand "$(sed -n 's/^CMAKE_COMMAND:INTERNAL=//p' "$SRC/build/CMakeCache.txt" | head -n1)"; fi
	add_cand cmake; add_cand cmake3
	local p
	for p in /opt/cmake*/bin/cmake /usr/local/cmake*/bin/cmake "$CMAKE_CACHE"/*/bin/cmake; do
		if [ -x "$p" ]; then add_cand "$p"; fi
	done
	return 0
}
order_cands() { # for Anope < 2.1: cmake older than 4 first
	[ "$NEED_OLD" = 1 ] && [ "${#CANDS[@]}" -gt 0 ] || return 0
	local old=() new=() c
	for c in "${CANDS[@]}"; do if [ "$(cmake_major "$c")" -lt 4 ]; then old+=("$c"); else new+=("$c"); fi; done
	CANDS=("${old[@]:-}" "${new[@]:-}")
	CANDS=($(printf '%s\n' "${CANDS[@]}" | sed '/^$/d'))
}

CMAKE_PIN_VERSION=3.31.10
CMAKE_SHA_X86_64=3cb3dd247b6a1de2d0f4b20c6fd4326c9024e894cebc9dc8699758887e566ca7
CMAKE_SHA_AARCH64=a343c6294f770742904e6a6792e0956b5ff8212abfb63cac99237de2e210fa0f
fetch_cmake() {
	[ "$(uname -s)" = Linux ] || return 1
	local arch sha name
	case "$(uname -m)" in
		x86_64|amd64) arch=x86_64; sha=$CMAKE_SHA_X86_64 ;;
		aarch64|arm64) arch=aarch64; sha=$CMAKE_SHA_AARCH64 ;;
		*) return 1 ;;
	esac
	command -v curl >/dev/null 2>&1 && command -v sha256sum >/dev/null 2>&1 && command -v tar >/dev/null 2>&1 || return 1
	[ -n "${HOME:-}" ] || return 1
	name="cmake-$CMAKE_PIN_VERSION-linux-$arch"
	echo "== downloading official CMake $CMAKE_PIN_VERSION ($arch) from GitHub into $CMAKE_CACHE"
	mkdir -p "$CMAKE_CACHE" || return 1
	curl -fsSL -o "$WORK/$name.tar.gz" "https://github.com/Kitware/CMake/releases/download/v$CMAKE_PIN_VERSION/$name.tar.gz" || return 1
	[ "$(sha256sum "$WORK/$name.tar.gz" | cut -d' ' -f1)" = "$sha" ] || { echo "ns_restore: CMake download failed its SHA-256 check; discarding it" >&2; return 1; }
	tar -xzf "$WORK/$name.tar.gz" -C "$CMAKE_CACHE" || return 1
	[ -n "$(cmake_major "$CMAKE_CACHE/$name/bin/cmake")" ] || { echo "ns_restore: the downloaded CMake does not run on this system (musl/Alpine, FreeBSD?)" >&2; return 1; }
	return 0
}

try_configure() { # $1 = cmake binary
	if [ "$REUSE" = 1 ]; then
		( cd "$BUILD" && "$1" . ) >"$WORK/cmake.log" 2>&1
	else
		rm -rf "$BUILD"; mkdir -p "$BUILD"
		( cd "$BUILD" && "$1" "$SRC" -DINSTDIR="$INSTDIR" ) >"$WORK/cmake.log" 2>&1
	fi
}

gather
if [ -n "$CMAKE_OPT" ]; then
	[ "${#CANDS[@]}" -gt 0 ] || die "--cmake $CMAKE_OPT is not a working cmake"
	if [ "$NEED_OLD" = 1 ] && [ "$(cmake_major "${CANDS[0]}")" -ge 4 ]; then
		echo "warning: this Anope version normally needs CMake older than 4.0; $(cmake_label "${CANDS[0]}") will probably fail" >&2
	fi
fi
order_cands

CMAKE=""; TRIED_OLD=0
for c in "${CANDS[@]:-}"; do
	[ -n "$c" ] || continue
	[ "$(cmake_major "$c")" -lt 4 ] && TRIED_OLD=1
	echo "== trying cmake $(cmake_label "$c") ($c)"
	if try_configure "$c"; then CMAKE="$c"; break; fi
done

if [ -z "$CMAKE" ] && [ "$NEED_OLD" = 1 ] && [ "$TRIED_OLD" = 0 ] && [ -z "$CMAKE_OPT" ] && [ "$FETCH" = 1 ]; then
	if fetch_cmake; then
		c="$CMAKE_CACHE/cmake-$CMAKE_PIN_VERSION-linux-$(uname -m | sed 's/amd64/x86_64/;s/arm64/aarch64/')/bin/cmake"
		echo "== trying cmake $(cmake_label "$c") ($c)"
		if try_configure "$c"; then CMAKE="$c"; fi
	else
		echo "ns_restore: could not fetch a CMake automatically on this system" >&2
	fi
fi

if [ -z "$CMAKE" ]; then
	[ -f "$WORK/cmake.log" ] && tail -n 20 "$WORK/cmake.log" >&2
	if [ "${#CANDS[@]}" -eq 0 ]; then echo "ns_restore: no cmake found on this system" >&2; fi
	if [ "$NEED_OLD" = 1 ]; then
		die "cmake failed. Anope ${VMAJ}.${VMIN}.x needs CMake older than 4.0. Install one (your package manager, or: pip install 'cmake<4') and pass it with --cmake PATH"
	fi
	die "cmake failed"
fi
echo "== using cmake $(cmake_label "$CMAKE")"

echo "== building ns_restore.so"
( cd "$BUILD" && make -j"$( (nproc 2>/dev/null || sysctl -n hw.ncpu 2>/dev/null || echo 1) )" ns_restore.so >"$WORK/make.log" 2>&1 ) ||
	{ tail -n 30 "$WORK/make.log" >&2; die "the build failed"; }

SO="$BUILD/modules/ns_restore.so"
[ -f "$SO" ] || die "the build produced no ns_restore.so"

install -m 0644 "$SO" "$MODDIR/ns_restore.so.new"
mv -f "$MODDIR/ns_restore.so.new" "$MODDIR/ns_restore.so"
if [ "$(id -u)" = 0 ]; then
	chown "$(stat -c %u:%g "$MODDIR" 2>/dev/null || stat -f %u:%g "$MODDIR")" "$MODDIR/ns_restore.so"
fi

echo "== installed $MODDIR/ns_restore.so"
echo "   add the ns_restore block to modules.conf and the two commands to nickserv.conf (see README),"
echo "   then restart Anope to load it."
