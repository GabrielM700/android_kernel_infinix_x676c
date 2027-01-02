#!/system/bin/sh
# Kernel 6.18 started the recovery. If that comes to nothing nobody sees why, and the command in
# misc starts it again and again. So its log, and that of the start before, go to sea-ofox on the
# partition "rescue", where Android's /cache is, and the fourth start in a row that did not last
# two minutes gives up and lets Android start. The partition is mounted only while something is
# written: recovery may want to format it.
case "$(uname -r)" in
6.18.*) ;;
*) exit 0 ;;
esac
part=/dev/block/by-name
dir=/sea618
mkdir -p $dir

open() {
	n=0
	until [ -e $part/rescue ]; do
		n=$((n + 1))
		[ $n -lt 20 ] || return 1
		sleep 1
	done
	mount -t ext4 $part/rescue $dir || return 1
	mkdir -p $dir/sea-ofox
}

close() {
	sync
	umount $dir
}

save() {
	open || return
	{
		echo "### $1"
		cat /proc/uptime
		ps -A -o PID,STAT,ETIME,NAME 2>/dev/null | grep -v "\\["
		echo "### dmesg"
		dmesg
		echo "### recovery.log"
		cat /tmp/recovery.log
	} > $dir/sea-ofox/now.log 2>&1
	close
}

if open; then
	d=$dir/sea-ofox
	tries=$(cat $d/tries 2>/dev/null)
	case "$tries" in '' | *[!0-9]*) tries=0 ;; esac
	tries=$((tries + 1))
	echo $tries > $d/tries
	[ -f $d/now.log ] && mv $d/now.log $d/before.log
	mount -t pstore pstore /sys/fs/pstore 2>/dev/null
	cat /sys/fs/pstore/console-ramoops* /sys/fs/pstore/dmesg-ramoops* > $d/crash.log 2>/dev/null
	[ -s $d/crash.log ] && cp $d/crash.log $d/crash-$tries.log
	close
	if [ $tries -ge 4 ]; then
		# only the command, 2 KiB; the slots' data follow it
		dd if=/dev/zero of=$part/misc bs=2048 count=1 conv=notrunc
		open && { rm -f $dir/sea-ofox/tries; close; }
		sync
		echo "sea618: $tries starts in a row, letting go" > /dev/kmsg
		reboot > /dev/kmsg 2>&1
		sleep 10
		setprop sys.powerctl reboot > /dev/kmsg 2>&1
		sleep 20
		# init does not listen: the kernel does it, nothing is mounted by now
		echo b > /proc/sysrq-trigger
	fi
fi
sleep 4
save "4 s"
sleep 8
save "12 s"
sleep 20
save "32 s"
sleep 30
save "62 s"
sleep 60
save "122 s, still here"
open && { rm -f $dir/sea-ofox/tries; close; }
rmdir $dir
