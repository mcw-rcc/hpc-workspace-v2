#!/bin/bash
# Run the privileged bats suites the way the tools are installed on a real system.
#   sudo .github/scripts/privileged-tests.sh setuid|cap
# Needs a built release preset. For a throwaway machine only (CI): it creates users, gives one of
# them sudo, and writes /etc/ws.conf, /tmp/ws, /tmp/<mode> and /work.
set -euo pipefail

mode=${1:-}
case "$mode" in setuid|cap) ;; *) echo "usage: $0 setuid|cap" >&2; exit 2 ;; esac
[ "$(id -u)" = 0 ] || { echo "run as root" >&2; exit 2; }
src=$(cd "$(dirname "$0")/../.." && pwd)
bin=$src/build/release/bin
[ -x "$bin/ws_allocate" ] || { echo "build the release preset first" >&2; exit 2; }

# the users and groups the tests expect, as in docker/ubuntu-24.04/Dockerfile
for u in usera userb vagrant; do useradd -m -U "$u"; done
useradd -m -g userb -G vagrant,usera mean-user-name
usermod -aG vagrant usera
usermod -aG usera,vagrant userb
usermod -aG usera,userb vagrant
echo 'usera ALL=(ALL) NOPASSWD: ALL' > /etc/sudoers.d/ws-privileged-tests
chmod 440 /etc/sudoers.d/ws-privileged-tests

# a copy the test user can read, wherever the checkout is
mkdir /work
cp -a "$src/bats" /work/
mkdir -p /work/build/release
cp -a "$bin" /work/build/release/
chown -R usera: /work

# the privileged tools, where the suites look for them. ws_restore_notest: ws_restore without its question to the user
inst=/tmp/$mode
mkdir -m 755 "$inst"
cp "$bin/ws_allocate" "$bin/ws_release" "$bin/ws_restore" "$inst/"
cp "$bin/ws_restore" "$inst/ws_restore_notest"
chown root:root "$inst"/*
if [ "$mode" = setuid ]; then
  chmod 4755 "$inst"/*
else
  chmod 755 "$inst"/*
  setcap 'CAP_DAC_OVERRIDE=p CAP_CHOWN=p CAP_FOWNER=p' "$inst/ws_allocate"
  setcap 'CAP_DAC_OVERRIDE=p CAP_CHOWN=p CAP_FOWNER=p' "$inst/ws_release"
  setcap 'CAP_DAC_OVERRIDE=p CAP_DAC_READ_SEARCH=p CAP_FOWNER=p' "$inst/ws_restore"
  setcap 'CAP_DAC_OVERRIDE=p CAP_DAC_READ_SEARCH=p CAP_FOWNER=p' "$inst/ws_restore_notest"
fi

# config and workspace directories; the DB user (dbuid in bats/ws.conf) is not the test user
install -m 644 "$src/bats/ws.conf" /etc/ws.conf
install -d -m 755 -o "$(sed -n 's/^dbuid: *//p' /etc/ws.conf)" -g "$(sed -n 's/^dbgid: *//p' /etc/ws.conf)" /tmp/ws
"$bin/ws_prepare"

cd /work
exec setpriv --reuid=usera --regid=usera --init-groups env HOME=/home/usera USER=usera LOGNAME=usera PRESET=release \
  PATH="$inst:/work/build/release/bin:/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin" \
  bats "bats/test_$mode"
