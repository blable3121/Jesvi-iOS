#!/bin/bash
# The lines of a log that matter, as annotations of a GitHub run: those can be read by anyone, the log itself only by
# who is signed in. First what looks like an error, then the log's end.
#
#   tools/ci-say.sh LOG...
set -u
say() {
	local title=$1 text
	text=$(cat)
	[ -n "$text" ] || return 0
	text=${text//'%'/'%25'}
	text=${text//$'\r'/}
	text=${text//$'\n'/'%0A'}
	echo "::error title=$title::$text"
}
for log in "$@"; do
	[ -s "$log" ] || continue
	name=$(basename "$log")
	grep -aE '(error|FAIL|fatal|undefined symbol|not in the repository|Traceback|Error [0-9]+)' "$log" | sort -u | head -40 | cut -c1-300 | say "$name: errors"
	tail -60 "$log" | cut -c1-300 | say "$name: its end"
done
