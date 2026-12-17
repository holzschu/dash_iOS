#!/bin/sh

fail() {
    printf 'FAIL: %s\n' "$1" >&2
    exit 1
}

# Autoconf expands its helper directory, then uses the original relative path.
unset CDPATH
mkdir config || fail 'create config'
: > config/config.sub
base=$PWD
OLDPWD=before
aux=$(cd ./config && pwd) || fail 'resolve config'
test "$aux" = "$base/config" || fail 'wrong helper directory'
test -f ./config/config.sub || fail 'command substitution changed the working directory'
test "$PWD:$OLDPWD" = "$base:before" || fail 'command substitution changed PWD or OLDPWD'
(cd config && test -f config.sub) || fail 'enter config'
test -f ./config/config.sub || fail 'subshell changed the working directory'
test "$PWD:$OLDPWD" = "$base:before" || fail 'subshell changed PWD or OLDPWD'
nested=$(cd config && (cd .. && test -f config/config.sub) && test -f config.sub && pwd) ||
    fail 'nested cd lost the outer working directory'
test "$nested" = "$base/config" || fail 'wrong nested directory'
failed=$(cd config && false) && fail 'lost failure status'
test -f ./config/config.sub || fail 'failed substitution changed the working directory'
test "$PWD:$OLDPWD" = "$base:before" || fail 'failed substitution changed PWD or OLDPWD'
printf '%s\n' 'PASS: inline working directories'
