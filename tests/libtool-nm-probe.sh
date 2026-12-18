#!/bin/sh

fail() {
    printf 'FAIL: %s\n' "$1" >&2
    exit 1
}

case ${1-} in
    nm)
        NM='nm'
        command -v "$NM" >/dev/null 2>&1 && fail 'nm must be absent'
        printf '%s\n' 'BEGIN nm -V capture'
        # LibYAML 0.2.7 configure:7286. Keep the case and merged stderr.
        # shellcheck disable=SC2006
        case `$NM -V 2>&1` in
            *'nm: not found'*) captured=yes ;;
            *) captured=no ;;
        esac
        printf '%s\n' 'RETURN nm -V capture'
        test "$captured" = yes || fail 'missing nm diagnostic was not captured'
        printf '%s\n' 'PASS nm -V capture'
        ;;
    tr)
        ECHO='printf %s\n'
        command -v tr >/dev/null 2>&1 || fail 'tr must be available'
        printf '%s\n' 'BEGIN printf/tr capture'
        # LibYAML 0.2.7 configure:7334. The original runs only on mingw/windows.
        # shellcheck disable=SC2006,SC2086
        opt_cr=`$ECHO 'x\{0,1\}' | tr x '\015'`
        status=$?
        printf '%s\n' 'RETURN printf/tr capture'
        test "$status" -eq 0 || fail "printf/tr exited $status"
        expected=$(printf '\015%s' '\{0,1\}')
        test "$opt_cr" = "$expected" || fail 'printf/tr captured the wrong bytes'
        printf '%s\n' 'PASS printf/tr capture'
        ;;
    *)
        printf '%s\n' 'usage: dash libtool-nm-probe.sh nm|tr' >&2
        exit 2
        ;;
esac
