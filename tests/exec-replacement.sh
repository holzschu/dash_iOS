#!/bin/sh
# Run with the Dash under test: dash tests/exec-replacement.sh
# Let the sentinel after exec run if the builtin mistakenly returns.
set -u

case ${1-} in
child)
	shift
	printf 'child=%s\n' "${DASH_EXEC_EXPORTED-unset}"
	printf 'argc=%s\n' "$#"
	printf 'arg=<%s>\n' "$@"
	exit 23
	;;
plain|replace)
	export DASH_EXEC_EXPORTED=no
	if [ "$1" = replace ]; then
		exec dash "$0" child 'two words' '' '$HOME; > *'
		printf '%s\n' resumed
		exit 99
	fi
	dash "$0" child 'two words' '' '$HOME; > *'
	exit "$?"
	;;
missing)
	exec dash-exec-regression-command-does-not-exist
	printf '%s\n' resumed
	exit 99
	;;
esac

receipt_dir=$PWD/.dash-exec-regression-$$
mkdir "$receipt_dir" || exit 1
trap 'rm -f "$receipt_dir/stdout"; rmdir "$receipt_dir"' EXIT

check() {
	mode=$1
	expected_status=$2
	expected_output=$3
	status=0
	dash "$0" "$mode" >"$receipt_dir/stdout" || status=$?
	output=$(cat "$receipt_dir/stdout") || exit 1
	if [ "$status" -ne "$expected_status" ] || [ "$output" != "$expected_output" ]; then
		printf '%s: expected exit %s and stdout <%s>, got exit %s and stdout <%s>\n' \
			"$mode" "$expected_status" "$expected_output" "$status" "$output" >&2
		exit 1
	fi
}

expected='child=no
argc=3
arg=<two words>
arg=<>
arg=<$HOME; > *>'
check plain 23 "$expected"
check missing 127 ''
check replace 23 "$expected"
printf '%s\n' 'PASS: Dash exec replacement'
