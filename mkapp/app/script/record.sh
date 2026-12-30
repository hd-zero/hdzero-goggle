#!/bin/sh
#
# Runs the record program, and starts it again when it crashes: without it there is no DVR and
# no live stream until the next power cycle, and the menu goes on believing that it records.
# (A new one writes an idle /tmp/record.dat, from which the menu learns that it does not.)
#
#   usage: record.sh &     after sourcing record-env.sh
#
# Exit status of the record program:
#   0            told to quit (gogglecmd -rec quit): done
#   1            an older one is still finishing (its lock is held): try again for a while
#   3            it could not clean up after itself (repair_pump_needs_restart): start it again
#   above 128    killed by a signal. By one that means a crash: start it again, not for ever.
#                By any other (killall record): done.
#
# The breakup repair is new, so it is the first suspect: when it was running at the time of a
# crash (REPAIR_ON exists, see repair_sys.h), it stays off until the next power cycle.

RECORD=${RECORD:-/mnt/app/app/record/record}
REPAIR_ON=${REPAIR_ON:-/tmp/repair_breakup.on}
REPAIR_OFF=${REPAIR_OFF:-/tmp/repair_breakup.off}
MAX_CRASHES=5
MAX_TRIES=10

crashes=0
tries=0
while true; do
	"$RECORD"
	status=$?
	case $status in
	1)
		tries=$((tries + 1))
		if [ $tries -ge $MAX_TRIES ]; then
			echo "record.sh: record does not start"
			exit 1
		fi
		;;
	3 | 132 | 134 | 135 | 136 | 137 | 139 | 142) # SIGILL ABRT BUS FPE KILL (out of memory) SEGV ALRM (repair_watchdog)
		tries=0
		crashes=$((crashes + 1))
		echo "record.sh: record crashed or gave up (status $status, $crashes of $MAX_CRASHES)"
		if [ -e "$REPAIR_ON" ]; then
			mv "$REPAIR_ON" "$REPAIR_OFF"
			echo "record.sh: the breakup repair was running: it stays off until the next power cycle"
		fi
		if [ $crashes -ge $MAX_CRASHES ]; then
			echo "record.sh: giving up"
			exit $status
		fi
		;;
	*)
		exit $status
		;;
	esac
	sleep 1
done
