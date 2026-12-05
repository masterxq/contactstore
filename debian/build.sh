#!/bin/bash
# SPDX-License-Identifier: LGPL-2.1-or-later
#
# debian/build.sh [OUT]: build the Debian package of the committed HEAD in a
# throwaway debian:forky container for this machine's architecture, into OUT
# (default ../contactstore-deb). The arm64 package comes from GitHub Actions,
# which runs this on an arm64 machine. Uncommitted changes are not part of the
# build. The autotests run during the build.
#
# TUXLING=1 (default): the build for the tuxling system. It needs KPeople with
# address books (libkf6people-dev >= 6.32.0-1+pd1) and KDAV with the privileges
# of address books (libkf6dav-dev >= 6.32.0-1+pd1) from the APT registry
# codeberg.org/tuxling, or from the .deb files in LOCAL_DEBS (absolute path).
# TUXLING=0: the build for general systems against Debian's KPeople (build
# profile pkg.contactstore.notuxling), version suffix ~notuxling.
#
# The version is <project version>+git<commit date UTC, YYYYMMDD.HHMMSS>
# .g<commit>, so every later commit builds a higher version.
set -euo pipefail
cd "$(dirname "$0")/.."
ARCH=${ARCH:-$(case $(uname -m) in aarch64) echo arm64 ;; x86_64) echo amd64 ;; *) uname -m ;; esac)}
SUITE=${SUITE:-forky}
TUXLING=${TUXLING:-1}
LOCAL_DEBS=${LOCAL_DEBS:-}
OUT=$(mkdir -p "${1:-../contactstore-deb}" && cd "${1:-../contactstore-deb}" && pwd)
fail() { echo "build.sh: $*" >&2; exit 1; }

[ -z "$(git status --porcelain --untracked-files=no)" ] \
	|| echo "build.sh: uncommitted changes are left out, building HEAD" >&2
up=$(sed -n 's/^project(contactstore .*VERSION \([0-9.]*\)).*/\1/p' CMakeLists.txt)
[ -n "$up" ] || fail "no project version in CMakeLists.txt"
stamp=$(TZ=UTC git log -1 --date=format-local:%Y%m%d.%H%M%S --format=%cd HEAD)
rev=$(git rev-parse --short=7 HEAD)
V=$up+git$stamp.g$rev
PROFILES=
case $TUXLING in
1) ;;
0) V=$V~notuxling; PROFILES=pkg.contactstore.notuxling ;;
*) fail "TUXLING must be 0 or 1" ;;
esac
if [ -n "$LOCAL_DEBS" ]; then
	[ -d "$LOCAL_DEBS" ] && ls "$LOCAL_DEBS"/*.deb > /dev/null 2>&1 || fail "no .deb files in $LOCAL_DEBS"
fi
echo "contactstore $V for $ARCH (tuxling $TUXLING)"

W=$(mktemp -d)
trap 'rm -rf "$W"' EXIT
S=$W/contactstore-$V
mkdir -p "$S" "$W/local"
git archive HEAD | tar -x -C "$S"
[ -z "$LOCAL_DEBS" ] || cp "$LOCAL_DEBS"/*.deb "$W/local/"

# This build's changelog entry, dated by the commit
branch=$(git rev-parse --abbrev-ref HEAD)
{
	printf 'contactstore (%s) %s; urgency=medium\n\n' "$V" "$SUITE"
	printf '  * Build of %s at %s.\n\n' "$branch" "$(git rev-parse HEAD)"
	printf ' -- %s  %s\n\n' "$(sed -n 's/^Maintainer: //p' debian/control)" "$(git log -1 --format=%cD HEAD)"
	cat debian/changelog
} > "$S/debian/changelog"

docker run --rm --platform "linux/$ARCH" -e V="$V" -e TUXLING="$TUXLING" -e PROFILES="$PROFILES" \
	-e HUID="$(id -u)" -e HGID="$(id -g)" -v "$W:/b" -v "$OUT:/out" "debian:$SUITE" sh -c '
set -eu
trap "chown -R \$HUID:\$HGID /out /b" EXIT
export DEBIAN_FRONTEND=noninteractive LC_ALL=C.UTF-8
cd /b/contactstore-$V
if [ "$TUXLING" = 1 ] && [ -z "$(ls /b/local)" ]; then
	# The registry is reached over https: certificates first, or apt skips it.
	apt-get update -qq > /tmp/apt.log 2>&1 || { tail -20 /tmp/apt.log; exit 1; }
	apt-get install -y -qq --no-install-recommends ca-certificates >> /tmp/apt.log 2>&1 || { tail -20 /tmp/apt.log; exit 1; }
	# Only the KPeople build of the registry is needed; everything else comes from Debian.
	cp debian/tuxling-registry.asc /usr/share/keyrings/tuxling-registry.asc
	printf "Types: deb\nURIs: https://codeberg.org/api/packages/tuxling/debian\nSuites: testing\nComponents: main\nSigned-By: /usr/share/keyrings/tuxling-registry.asc\n" \
		> /etc/apt/sources.list.d/tuxling.sources
	printf "Package: src:kf6-kpeople\nPin: origin codeberg.org\nPin-Priority: 1001\n" > /etc/apt/preferences.d/tuxling
fi
apt-get update -qq > /tmp/apt.log 2>&1 || { tail -20 /tmp/apt.log; exit 1; }
apt-get install -y -qq --no-install-recommends build-essential dpkg-dev fakeroot ca-certificates xz-utils >> /tmp/apt.log 2>&1 \
	|| { tail -20 /tmp/apt.log; exit 1; }
if [ -n "$(ls /b/local)" ]; then
	apt-get install -y -qq --no-install-recommends $(ls /b/local/*.deb | grep -v dbgsym) >> /tmp/apt.log 2>&1 || { tail -40 /tmp/apt.log; exit 1; }
fi
export DEB_BUILD_PROFILES="$PROFILES"
apt-get build-dep -y --arch-only --no-install-recommends ${PROFILES:+-P $PROFILES} ./ >> /tmp/apt.log 2>&1 || { tail -40 /tmp/apt.log; exit 1; }
export DEB_BUILD_OPTIONS="noautodbgsym parallel=$(nproc)"
dpkg-buildpackage --build=source,any -us -uc ${PROFILES:+-P$PROFILES} > /b/build.log 2>&1 || { cp /b/build.log /out/failed_build.log; tail -80 /b/build.log; exit 1; }
cd /b
cp contactstore_$V*.deb contactstore_$V.dsc contactstore_$V.tar.* contactstore_$V*.buildinfo /out/
cp build.log /out/contactstore_${V}_build.log'

cd "$OUT"
deb=contactstore_${V}_$ARCH.deb
[ -f "$deb" ] || fail "no $deb"
dpkg-deb -c "$deb" > "$W/contents"
grep -q '/contactstored$' "$W/contents" || fail "$deb: no contactstored"
grep -q '/qt6/plugins/kpeople/datasource/contactstore.so$' "$W/contents" || fail "$deb: no KPeople plugin"
grep -q '/usr/lib/systemd/user/contactstored.service$' "$W/contents" || fail "$deb: no contactstored.service"
grep -q '/usr/share/dbus-1/services/io.github.masterxq.ContactStore1.service$' "$W/contents" || fail "$deb: no D-Bus service file"
grep -q '/usr/share/applications/io.github.masterxq.contactstore.desktop$' "$W/contents" || fail "$deb: no desktop entry for KOnlineAccounts"
if [ "$TUXLING" = 1 ]; then
	dpkg-deb -f "$deb" Depends | grep -qE 'libkf6peoplebackend6 \(>= 6\.32\.0-1\+pd[0-9]+' || fail "$deb: no dependency on KPeople with address books"
fi
sha256sum -- contactstore_"$V"_* contactstore_"$V".* > SHA256SUMS."$V"
cp SHA256SUMS."$V" SHA256SUMS
echo "version=$V" > VERSION
cat SHA256SUMS
