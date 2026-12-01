#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Adapted from piano-pmset-defaults.sh, copyright (c) 2026, Leo Zhang
# (Origin: lenzhang/UniXNU-xiaomipad8pro@751a0a12a6169c1af1d1d9f3e2b7ae2a8bd004cb).
#
# Apply standby-safe powerd settings once per power source unless the user already
# configured System Sleep Timer or Display Sleep Timer for that source:
#   Battery Power: sleep 5 displaysleep 2 hibernatemode 0 standby 0 autopoweroff 0 powernap 0 tcpkeepalive 0 womp 0
#   AC Power:      sleep 0 displaysleep 10 hibernatemode 0 standby 0 autopoweroff 0 powernap 0 tcpkeepalive 0 womp 0
set -u
R=${ERHAI_PMSET_ROOT:-}
STATE=$R/private/var/db/erhai-pmset
MARK=$STATE/defaults
PREFS=$R/Library/Preferences
WAIT_TRIES=${ERHAI_PMSET_WAIT_TRIES:-15}
WAIT_SLEEP=${ERHAI_PMSET_WAIT_SLEEP:-1}
BATTERY='sleep 5 displaysleep 2 hibernatemode 0 standby 0 autopoweroff 0 powernap 0 tcpkeepalive 0 womp 0'
AC='sleep 0 displaysleep 10 hibernatemode 0 standby 0 autopoweroff 0 powernap 0 tcpkeepalive 0 womp 0'

say() {
  echo "erhai-pmset-defaults: $*"
  logger -t erhai-pmset-defaults "$*" 2>/dev/null || true
}

prefs_sum() {
  set -- "$PREFS"/com.apple.PowerManagement*.plist
  [ -e "$1" ] || { echo none; return; }
  cat "$@" | shasum -a 256 | cut -d' ' -f1
}

timers_set() {
  for f in "$PREFS"/com.apple.PowerManagement*.plist; do
    [ -e "$f" ] || continue
    for k in 'System Sleep Timer' 'Display Sleep Timer'; do
      plutil -extract "$1.$k" raw -o - "$f" >/dev/null 2>&1 && return 0
    done
  done
  return 1
}

state() { [ -f "$MARK" ] && grep "^$1 " "$MARK" | tail -1 | cut -d' ' -f2; }

mkdir -p "$STATE"
[ "$(state battery)" != '' ] && [ "$(state ac)" != '' ] && exit 0

custom=$(pmset -g custom 2>/dev/null || true)
if [ "$(state battery)" = '' ]; then
  try=0
  while ! printf '%s\n' "$custom" | grep -q '^Battery Power:$' && [ "$try" -lt "$WAIT_TRIES" ]; do
    sleep "$WAIT_SLEEP"
    try=$((try + 1))
    custom=$(pmset -g custom 2>/dev/null || true)
  done
fi

ours=$(state prefs)
now=$(prefs_sum)

for source in battery ac; do
  [ "$(state "$source")" = '' ] || continue
  case $source in
    battery) name='Battery Power' flag=-b list=$BATTERY ;;
    ac)      name='AC Power'      flag=-c list=$AC ;;
  esac
  if [ "$now" != "${ours:-none}" ] && timers_set "$name"; then
    echo "$source skipped owner timers already set" >> "$MARK"
    say "$name: owner timers already set; kept as-is"
    continue
  fi
  section=$(printf '%s\n' "$custom" | awk -v s="$name:" '$0 == s {on = 1; next} /^[^ ]/ {on = 0} on')
  if [ -z "$section" ]; then
    say "$name: not offered by pmset yet; will retry at next boot"
    continue
  fi
  done_keys= left=
  set -- $list
  while [ $# -ge 2 ]; do
    if printf '%s\n' "$section" | grep -Eq "^ +$1 "; then
      if pmset "$flag" "$1" "$2" >/dev/null 2>&1; then
        done_keys="$done_keys $1 $2"
      else
        left="$left $1(failed)"
      fi
    else
      left="$left $1"
    fi
    shift 2
  done
  echo "$source applied$done_keys" >> "$MARK"
  say "$name: set$done_keys${left:+; unsupported:$left}"
done

sed_tmp=$MARK.tmp
grep -v '^prefs ' "$MARK" > "$sed_tmp" 2>/dev/null || true
echo "prefs $(prefs_sum)" >> "$sed_tmp"
mv "$sed_tmp" "$MARK"
exit 0
