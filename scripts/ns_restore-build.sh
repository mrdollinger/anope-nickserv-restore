#!/bin/bash
# ns_restore-build.sh - build ns_restore.so against the *stock* Ubuntu/Debian anope package.
#
# TARGET: Ubuntu, and any distribution that installs Anope from Debian's `anope` package with
# Debian's layout (config in /etc/anope, modules in /usr/lib/anope/modules, data in
# /var/lib/anope/db, logs in /var/log/anope): Debian, Ubuntu, Linux Mint, Pop!_OS, Raspberry Pi OS,
# Kali, Devuan, MX Linux and other apt/dpkg-based derivatives.
# NOT for an Anope you compiled yourself, or on RPM/Arch/Alpine/Gentoo/BSD systems: use
# ns_restore-build-standard.sh there (upstream layout: <instdir>/lib/modules, <instdir>/data, ...).
#
# You keep using Ubuntu's anope package as it is. This script only builds the one extra module
# from Ubuntu's own anope source package (same version, same patches, same configure flags as the
# package) and drops ns_restore.so into the package's module directory.
#
# Usage (as root):
#   ns_restore-build.sh [--if-needed] [--cpp /path/to/ns_restore.cpp]   build and install the module
#   ns_restore-build.sh --check                                         build nothing; report (and flag) if a rebuild is due
#   ns_restore-build.sh --install-hook                                  also rebuild automatically after apt upgrades anope
#   ns_restore-build.sh --remove-hook
#
# When a rebuild is due but did not happen (the build failed, or --check finds the module out of
# date) a one-line reason is written to /var/lib/anope/db/ns_restore.needs-rebuild. The module
# reads that file and has NickServ tell the accounts in its "notify" option. A good build deletes it.
#
# Needs:  sudo apt install build-essential cmake dpkg-dev
#         and a deb-src line for your Ubuntu release (see the end of this file).
#
# After a (re)build, restart anope to load the new module:  sudo systemctl restart anope

set -euo pipefail

# This script runs as root (and from an apt hook), so it ignores its environment unless
# NS_RESTORE_TESTING=1: a poisoned environment must not be able to redirect a root build.
export PATH=/usr/sbin:/usr/bin:/sbin:/bin
if [ "${NS_RESTORE_TESTING:-0}" = 1 ]; then
	PKG="${NS_RESTORE_PKG:-anope}"
	CPP="${NS_RESTORE_CPP:-/usr/local/share/ns_restore/ns_restore.cpp}"
	DEST="${NS_RESTORE_DESTDIR:-/usr/lib/anope/modules}"
	STATE="${NS_RESTORE_STATE:-/var/lib/ns_restore}"
	FLAG="${NS_RESTORE_FLAG:-/var/lib/anope/db/ns_restore.needs-rebuild}"
	CMAKE="${CMAKE:-cmake}"
else
	PKG=anope
	CPP=/usr/local/share/ns_restore/ns_restore.cpp
	DEST=/usr/lib/anope/modules
	STATE=/var/lib/ns_restore
	FLAG=/var/lib/anope/db/ns_restore.needs-rebuild
	CMAKE=cmake
	unset NS_RESTORE_VERSION NS_RESTORE_SRCDIR
fi
HOOK=/etc/apt/apt.conf.d/99ns-restore
CRON=/etc/cron.daily/ns-restore-check
SELF=/usr/local/sbin/ns_restore-build.sh

IF_NEEDED=0
ACTION=build
while [ $# -gt 0 ]; do
	case "$1" in
		--if-needed) IF_NEEDED=1 ;;
		--cpp) CPP="$2"; shift ;;
		--check) ACTION=check ;;
		--install-hook) ACTION=install-hook ;;
		--remove-hook) ACTION=remove-hook ;;
		-h|--help) sed -n '2,28p' "$0"; exit 0 ;;
		*) echo "unknown option: $1" >&2; exit 2 ;;
	esac
	shift
done

if [ "$ACTION" = remove-hook ]; then
	rm -f "$HOOK" "$CRON"
	echo "removed $HOOK and $CRON"
	exit 0
fi

if [ "$ACTION" = install-hook ]; then
	install -d /usr/local/sbin /usr/local/share/ns_restore
	if [ "$(readlink -f "$0")" != "$SELF" ]; then install -m 0755 "$0" "$SELF"; fi
	if [ -f "$CPP" ] && [ "$CPP" != /usr/local/share/ns_restore/ns_restore.cpp ]; then
		install -m 0644 "$CPP" /usr/local/share/ns_restore/ns_restore.cpp
	fi
	cat > "$HOOK" <<EOF
// Rebuild the ns_restore module whenever the anope package changes version.
DPkg::Post-Invoke { "if [ -x $SELF ]; then $SELF --if-needed || echo 'ns_restore: rebuild FAILED - run $SELF by hand before restarting anope' >&2; fi"; };
EOF
	# Safety net for the case where the hook above did not run (for example anope was installed
	# with plain dpkg -i): once a day, check the module is still current. It prints something,
	# and so cron mails root, only when a rebuild is due.
	cat > "$CRON" <<EOF
#!/bin/sh
# Warn if the ns_restore module is out of date for the installed anope package.
[ -x $SELF ] && exec $SELF --check
exit 0
EOF
	chmod 0755 "$CRON"
	echo "installed $SELF, $HOOK and $CRON"
	exit 0
fi

# ---- helpers for the rebuild warning ----

FLAG_CHANGED=0

# flag_set "reason": write the one-line reason where the module looks for it (only if it changed)
flag_set() {
	local text old=""
	text="$(printf '%s' "$1" | tr -d '\r\n' | cut -c1-300)"
	# never create the anope data directory ourselves: if it is missing, anope is not set up
	[ -d "$(dirname "$FLAG")" ] || return 0
	[ -f "$FLAG" ] && old="$(head -n1 "$FLAG" 2>/dev/null || true)"
	if [ "$old" != "$text" ]; then
		printf '%s\n' "$text" > "$FLAG.new" && chmod 0644 "$FLAG.new" && mv -f "$FLAG.new" "$FLAG" || true
		FLAG_CHANGED=1
	fi
}

flag_clear() {
	rm -f "$FLAG"
}

# a mail to root, if this machine can send one (silent when it cannot)
send_mail() {
	if command -v mail >/dev/null 2>&1; then
		printf '%s\n' "$2" | mail -s "$1" root >/dev/null 2>&1 || true
	fi
}

# fail "message" [logfile]: say what went wrong, leave the warning flag for the module, stop
fail() {
	echo "ns_restore: $1" >&2
	if [ -n "${2:-}" ] && [ -f "$2" ]; then tail -n 30 "$2" >&2; fi
	flag_set "rebuild for $PKG $VERSION FAILED: $1. The module may not load after the next restart"
	if [ "$IF_NEEDED" = 1 ] && [ "$FLAG_CHANGED" = 1 ]; then
		send_mail "ns_restore: rebuild failed on $(hostname)" "The ns_restore module could not be rebuilt for $PKG $VERSION: $1
Run $SELF by hand, then restart anope."
	fi
	exit 1
}

# ---- build ----

if [ "$(id -u)" != 0 ] && [ "${NS_RESTORE_TESTING:-0}" != 1 ]; then
	echo "run as root (it installs into $DEST)" >&2
	exit 1
fi

# one run at a time (the apt hook, the daily check and a manual run must not overlap)
install -d "$STATE"
exec 9>"$STATE/lock"
if ! flock -n 9; then
	if [ "$IF_NEEDED" = 1 ] || [ "$ACTION" = check ]; then exit 0; fi
	echo "another ns_restore build is already running" >&2
	exit 1
fi

VERSION="${NS_RESTORE_VERSION:-$(dpkg-query -W -f='${Version}' "$PKG" 2>/dev/null || true)}"
if [ -z "$VERSION" ]; then
	# nothing to do (and nothing to complain about) when run from the apt hook on a machine without anope
	[ "$IF_NEEDED" = 1 ] || [ "$ACTION" = check ] && exit 0
	echo "the $PKG package is not installed" >&2
	exit 1
fi

if [ ! -f "$CPP" ]; then
	if [ "$ACTION" = check ]; then
		echo "cannot find ns_restore.cpp at $CPP (use --cpp)" >&2
		exit 1
	fi
	fail "cannot find ns_restore.cpp at $CPP (use --cpp)"
fi

STAMP="$STATE/built-for"
CPPSUM="$(sha256sum "$CPP" | cut -d' ' -f1)"
BUILT="$(cat "$STAMP" 2>/dev/null || true)"

is_current() {
	[ -f "$STAMP" ] && [ -f "$DEST/ns_restore.so" ] && [ "$BUILT" = "$VERSION $CPPSUM" ]
}

if [ "$ACTION" = check ]; then
	if is_current; then
		flag_clear
		exit 0
	fi
	if [ ! -f "$DEST/ns_restore.so" ]; then
		WHY="$PKG $VERSION is installed but ns_restore.so is missing"
	elif [ -z "$BUILT" ]; then
		WHY="$PKG $VERSION is installed but there is no record of ns_restore.so being built"
	elif [ "${BUILT% *}" != "$VERSION" ]; then
		WHY="$PKG $VERSION is installed but ns_restore.so was built for ${BUILT% *}"
	else
		WHY="ns_restore.cpp has changed since ns_restore.so was built"
	fi
	flag_set "rebuild due: $WHY"
	echo "ns_restore: rebuild due: $WHY. Run $SELF, then restart anope." >&2
	exit 3
fi

if [ "$IF_NEEDED" = 1 ] && is_current; then
	flag_clear
	exit 0
fi

WORK="$(mktemp -d /tmp/ns_restore-build.XXXXXX)"
trap 'rm -rf "$WORK"' EXIT

if [ -n "${NS_RESTORE_SRCDIR:-}" ]; then
	# testing: use an already unpacked, already patched source tree
	SRC="$NS_RESTORE_SRCDIR"
else
	echo "== fetching the source of $PKG $VERSION (with Ubuntu's patches applied)"
	( cd "$WORK" && apt-get source --quiet "$PKG=$VERSION" >"$WORK/source.log" 2>&1 ) || {
		echo "Enable source repositories first, e.g.:" >&2
		echo "  sudo sed -i 's/^Types: deb\$/Types: deb deb-src/' /etc/apt/sources.list.d/ubuntu.sources && sudo apt update" >&2
		fail "apt-get source failed (is deb-src enabled, and is the source for $VERSION published yet?)" "$WORK/source.log"
	}
	SRC="$(find "$WORK" -maxdepth 1 -mindepth 1 -type d | head -n1)"
fi

[ -d "$SRC/modules/third" ] || fail "the anope source tree has no modules/third directory"

echo "== building ns_restore against $SRC"
BUILD="$WORK/build"
mkdir -p "$BUILD"
cp "$CPP" "$SRC/modules/third/ns_restore.cpp"

CXXFLAGS_DEB="$(dpkg-buildflags --get CXXFLAGS 2>/dev/null || echo '-O2')"
# same configuration the Debian/Ubuntu package is built with (see debian/rules)
( cd "$BUILD" && "$CMAKE" "$SRC" \
	-DCMAKE_INSTALL_PREFIX=/usr -DCMAKE_BUILD_TYPE=None -DCMAKE_CXX_FLAGS="$CXXFLAGS_DEB" \
	-DINSTDIR=/usr -DBIN_DIR=sbin -DDB_DIR=share/anope/data -DCONF_DIR=share/doc/anope/examples \
	-DLIB_DIR=lib/anope -DLOCALE_DIR=share/anope/locale -DLOGS_DIR=../var/log/anope \
	-DPROGRAM_NAME=anope -DREPRODUCIBLE_BUILD=1 -DDISABLE_TOOLS=1 >"$WORK/cmake.log" 2>&1 ) ||
	fail "cmake failed (are build-essential cmake dpkg-dev installed?)" "$WORK/cmake.log"

( cd "$BUILD" && make -j"$(nproc)" ns_restore.so >"$WORK/make.log" 2>&1 ) ||
	fail "the build failed" "$WORK/make.log"

SO="$BUILD/modules/ns_restore.so"
[ -f "$SO" ] || fail "the build produced no ns_restore.so"

install -d "$DEST" "$STATE"
install -m 0644 "$SO" "$DEST/ns_restore.so.new"
mv -f "$DEST/ns_restore.so.new" "$DEST/ns_restore.so"
echo "$VERSION $CPPSUM" > "$STAMP"
flag_clear

echo "== installed $DEST/ns_restore.so (built for $PKG $VERSION)"
echo "   restart anope to load it:  systemctl restart anope"

# To enable source packages on Ubuntu 24.04 / 26.04 (deb822 format):
#   sudo sed -i 's/^Types: deb$/Types: deb deb-src/' /etc/apt/sources.list.d/ubuntu.sources
#   sudo apt update
