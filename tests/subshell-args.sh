#!/bin/sh
# Autoconf probes positional parameters in a subshell before parsing options.
set -- --help 'two words'
(set x; test x = "$1") || exit 1
test "$#" = 2 && test "$1" = --help && test "$2" = 'two words' || exit 2
(shift; test "$1" = 'two words'; exit 23)
test "$?" = 23 && test "$#" = 2 && test "$1" = --help && test "$2" = 'two words' || exit 3
printf '%s\n' 'PASS: subshell positional parameters'
