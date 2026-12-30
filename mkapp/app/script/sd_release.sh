# For the scripts that work on the SD card itself (formatsd.sh, chkfixsd.sh), which source this.

# The processes that have a file on the card open or are in a folder there, for the log. (Files deleted
# since count too.)
sd_users() {
	for fd in /proc/[0-9]*/fd/* /proc/[0-9]*/cwd; do
		file=$(readlink "$fd" 2> /dev/null)
		case $file in /mnt/extsd | /mnt/extsd/*) pid=${fd#/proc/}; pid=${pid%%/*}; echo "still open: $file by $(cat "/proc/$pid/comm" 2> /dev/null) ($pid)" ;; esac
	done
}

# Has everything let go of the card and unmounts it. Fails if it is still mounted after that:
# then the card must be left alone, since something may still write to it.
sd_release() {
	# first the one that would start the record program again
	killall record.sh
	/mnt/app/app/record/gogglecmd -rec quit
	/mnt/app/app/record/gogglecmd -sds quit

	# A recording that has to be finished takes a few seconds. As long as any file on the card is
	# open, umount refuses.
	tries=0
	while [ $tries -lt 15 ]; do
		# again each time: the record program misses what comes while it still starts
		[ $tries -eq 0 ] || /mnt/app/app/record/gogglecmd -rec quit
		sleep 1
		if umount /mnt/extsd; then
			echo "Umounting SD Card: SUCCESS"
			return 0
		fi
		# not mounted in the first place: a card that cannot be read, which is what they are for
		# (only if the list could be read: something is always mounted)
		mounts=$(cat /proc/mounts 2> /dev/null) || mounts=
		case $mounts in
		"" | *" /mnt/extsd "*) ;;
		*)
			echo "Umounting SD Card: was not mounted"
			return 0
			;;
		esac
		tries=$((tries + 1))
	done
	echo "Umounting SD Card: FAILURE"
	sd_users
	return 1
}

# Starts again what sd_release has ended; as rc.sh does, with the record program's log on the card if there
# is one. (If that cannot be written, the shell would not even start the program.)
sd_resume() {
	if [ -e /mnt/extsd/RECORD.log ] && (: >> /mnt/extsd/RECORD.log) 2> /dev/null; then
		/mnt/app/script/record.sh >> /mnt/extsd/RECORD.log 2>&1 &
	else
		/mnt/app/script/record.sh &
	fi
	/mnt/app/app/record/sdstat &
}
