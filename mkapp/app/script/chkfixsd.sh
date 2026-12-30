#!/bin/sh

source /mnt/app/app/record/record-env.sh
. /mnt/app/script/sd_release.sh

sd_release
RELEASED=$?

BLKDEV=/dev/mmcblk0p1
if [ ! -b "$BLKDEV" ]; then
    BLKDEV=/dev/mmcblk0
fi

rm -f /tmp/fsck.result
if [ $RELEASED -eq 0 ]; then
    /bin/fsck.fat -y "$BLKDEV" > /tmp/fsck.log 2>&1
    RESULT=$?
else
    echo "the card is still in use: not checked" > /tmp/fsck.log
    RESULT=8 # as fsck.fat does when it cannot work
fi
echo "fsck result: $RESULT" >> /tmp/fsck.log
echo $RESULT > /tmp/fsck.result

if [ $RELEASED -eq 0 ]; then
    echo "Mounting SD Card"
    if mount "$BLKDEV" /mnt/extsd; then
        echo "Mounting SD Card: SUCCESS"
    else
        echo "Mounting SD Card: FAILURE"
    fi
fi
sleep 1

sd_resume
