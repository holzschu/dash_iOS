#!/bin/sh

fail() {
    printf 'FAIL: %s\n' "$1" >&2
    exit 1
}

if test "${1-}" = error; then
    dash_plain=caller
    unset dash_new
    trap '
        test "$?" -ne 0 && test "$dash_plain:${dash_new+x}" = "caller:" ||
            fail "subshell shell error"
        printf "%s\n" "PASS: subshell variable bindings after a shell error"
        exit 0
    ' EXIT
    (dash_plain=child; dash_new=child; export bad-name=invalid)
    exit "$?"
fi

# Autoconf probes each separator with a throwaway PATH and FPATH.
caller_path=$PATH:/usr/bin
PATH=$caller_path
export PATH
FPATH=caller
(PATH='/bin;/bin'; FPATH=$PATH; sh -c :) >/dev/null 2>&1
(PATH='/bin:/bin'; FPATH=$PATH; sh -c :) >/dev/null 2>&1 ||
    fail 'colon PATH probe could not run sh'
test "$PATH" = "$caller_path" && test "$FPATH" = caller ||
    fail 'PATH probe changed caller bindings'
command -v sh >/dev/null || fail 'caller PATH no longer resolves sh'

unset dash_plain dash_exported dash_new dash_missing dash_nested
dash_plain=caller
export dash_exported=caller
(
    export dash_plain
    dash_plain=child
    unset dash_exported
    readonly dash_new=child
    export dash_missing
    (
        unset dash_plain
        dash_nested=grandchild
        export dash_exported=grandchild
        test "${dash_plain+x}:$dash_nested:$dash_exported" = ':grandchild:grandchild'
    ) || exit 2
    test "$dash_plain:${dash_exported+x}:${dash_nested+x}" = 'child::' || exit 3
    readonly dash_plain
) || fail 'nested bindings'
test "$dash_plain:$dash_exported:${dash_new+x}" = 'caller:caller:' ||
    fail 'caller values and new variables'

case "$(export -p)" in
    *dash_plain*|*dash_missing*) fail 'subshell export flags leaked' ;;
esac
case "$(export -p)" in
    *dash_exported=*) ;;
    *) fail 'caller export flag disappeared' ;;
esac

# A nonzero exit must unwind the bindings as well.
(dash_plain=exit; unset dash_exported; exit 23)
test "$?:$dash_plain:$dash_exported" = '23:caller:caller' ||
    fail 'nonzero subshell exit'
dash_new=reusable || fail 'subshell readonly flag leaked'

change_vars() {
    local dash_plain=function
    (
        local dash_nested=subshell
        dash_plain=subshell
        dash_exported=subshell
        test "$dash_nested:$dash_plain" = 'subshell:subshell'
    ) || return
    test "$dash_plain:$dash_exported" = 'function:caller' || return 1
    test -z "${dash_nested+x}" || return 1
    dash_exported=function
}
change_vars && test "$dash_plain:$dash_exported" = 'caller:function' ||
    fail 'regular function bindings'

printf '%s\n' 'PASS: subshell variable bindings'
