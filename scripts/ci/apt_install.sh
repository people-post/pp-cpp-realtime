#!/usr/bin/env bash
# Installs Ubuntu packages on a CI runner: apt_install.sh <package>...
# A mirror that stops answering holds apt for as long as the job may run, so a try has five minutes, and there are
# three.
set -euo pipefail

[ $# -gt 0 ] || { echo "usage: apt_install.sh <package>..." >&2; exit 2; }

limit_s=${APT_TRY_LIMIT_S:-300}
for try in 1 2 3; do
  if sudo timeout --kill-after=10 "$limit_s" sh -c 'apt-get update && apt-get install -y "$@"' apt_install "$@"; then
    exit 0
  fi
  echo "::warning::apt did not install the packages (try $try of 3)"
  sudo dpkg --configure -a || true # a try that ended while it unpacked
done
exit 1
