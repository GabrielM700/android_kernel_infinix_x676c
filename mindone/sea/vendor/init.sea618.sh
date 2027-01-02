#!/vendor/bin/sh
# Redmi Note 12S on kernel 6.18, see init.sea618.rc. Its modules are in /odm_dlkm, so that
# those of kernel 6.6 can stay where they are; on that kernel nothing here does anything.
PATH=/vendor/bin
case "$(uname -r)" in
6.18.*) ;;
*) exit 0 ;;
esac

modules=/odm_dlkm/lib/modules
cpufreq=/sys/devices/system/cpu/cpufreq
battery=/sys/class/power_supply/battery/capacity
state=/data/vendor/sea/state
gauge=/mnt/vendor/nvcfg/fg/old_fg_data0
cycles=/mnt/vendor/nvcfg/fg/sea_cycles

prop() {
	n=0
	until setprop "$1" "$2"; do
		n=$((n + 1))
		[ $n -lt 100 ] || break
	done
}

number() {
	case "$1" in
	'' | *[!0-9]*) echo 0 ;;
	*) echo "$1" ;;
	esac
}

# What the phone is asked to do beyond the stock settings, and whether it stood it: @falls
# times it went down within the hour, @running is the boot that is trying right now.
keep() {
	echo "falls=$falls running=$1" > $state
	sync
}

recall() {
	falls=0 running=
	[ -e $state ] || return
	read -r line < $state
	for word in $line; do
		case "$word" in
		falls=*) falls=$(number "${word#falls=}") ;;
		running=*) running=${word#running=} ;;
		esac
	done
}

governor() {
	for p in $cpufreq/policy*; do
		grep -qw "$1" $p/scaling_available_governors || return
		echo "$1" > $p/scaling_governor
	done
	# as with kernel 6.6: up after 1 ms, down after 4
	for p in $cpufreq/policy*/$1; do
		[ -e $p/up_rate_limit_us ] || continue
		echo 1000 > $p/up_rate_limit_us
		echo 4000 > $p/down_rate_limit_us
	done
}

case "$1" in
modules)
	prop vendor.sea.kernel 6.18
	modprobe -a -d $modules $(cat $modules/modules.load)
	# The boot loader leaves clocks on, and any one of them keeps the phone from sleeping
	# deeply. The drivers have taken theirs by now, and the screen is still on: with it
	# off, its own clocks cannot be reached.
	grep -q androidboot.mode=charger /proc/cmdline ||
		insmod $modules/clk-disable-unused.ko
	prop vendor.all.modules.ready 1
	;;
cycles)
	# How often the battery was charged. The gauge program of 6.6 keeps 65 numbers: the
	# third is their size, the twelfth the cycles. That file is only read.
	old=0
	[ "$(od -An -tu4 -j8 -N4 $gauge | tr -d ' ')" = 260 ] &&
		old=$(number "$(od -An -tu4 -j44 -N4 $gauge | tr -d ' ')")
	[ "$old" -le 5000 ] || old=0
	own=$(number "$(cat $cycles)")
	[ "$own" -le "$old" ] || old=$own
	[ "$old" -eq 0 ] || echo "$old" > /sys/module/sea_battery/parameters/cycles
	;;
save)
	now=$(number "$(cat /sys/class/power_supply/battery/cycle_count)")
	[ "$now" -eq 0 ] || echo "$now" > $cycles
	;;
tune)
	# persist.vendor.sea.sched: eas (as if unset), hybrid, hmp or walt
	# persist.vendor.sea.gov: sugov_ext (as if unset, walt with the scheduler walt), or another
	# persist.vendor.sea.oc: 0 for none; only the boot image with KernelSU allows it at all
	sched=$(getprop persist.vendor.sea.sched)
	gov=$(getprop persist.vendor.sea.gov)
	oc=$(getprop persist.vendor.sea.oc)
	boot=$(cat /proc/sys/kernel/random/boot_id)
	recall
	if [ -n "$running" ] && [ "$running" != "$boot" ]; then
		falls=$((falls + 1))
		[ $falls -le 3 ] || falls=3
	fi
	[ "$falls" -lt 1 ] || [ "$sched" != walt ] || sched=eas gov=
	if [ "$falls" -ge 3 ]; then
		sched=eas gov=schedutil
	fi
	case "$sched" in
	hybrid | hmp | walt) ;;
	*) sched=eas ;;
	esac
	# before anything that could bring the phone down
	keep "$boot"

	insmod $modules/sugov_ext.ko
	insmod $modules/sea-hmp.ko
	if [ $sched = walt ]; then
		echo eas > /sys/module/sea_hmp/parameters/mode
		[ -d /sys/module/sched_walt ] || insmod $modules/sched-walt.ko
		if [ -d /sys/module/sched_walt ]; then
			# its governor is there a moment later
			n=0
			until grep -qw walt $cpufreq/policy6/scaling_available_governors || [ $n -ge 10 ]; do
				sleep 1
				n=$((n + 1))
			done
			governor "${gov:-walt}"
		else
			sched=eas
			governor sugov_ext
		fi
	else
		governor "${gov:-sugov_ext}"
		echo $sched > /sys/module/sea_hmp/parameters/mode
	fi
	prop vendor.sea.sched "$sched $(cat $cpufreq/policy6/scaling_governor)"

	# only the GPU: 2400 and 2125 MHz on the A76 brought the phone down, there is no voltage for it
	gpu=0
	if [ "$oc" != 0 ] && grep -q "sea\.oc=1" /proc/cmdline; then
		case $falls in
		0) gpu=1100000 ;;
		1) gpu=1000000 ;;
		esac
	fi
	if [ $gpu != 0 ]; then
		sleep 20
		echo $gpu > /sys/module/mtk_gpufreq_mt6781/parameters/max_khz
		prop vendor.sea.oc "$gpu"
	else
		echo 2050000 > /sys/module/sea_cpufreq/parameters/a76_max_khz
		echo 950000 > /sys/module/mtk_gpufreq_mt6781/parameters/max_khz
		prop vendor.sea.oc off
	fi
	prop vendor.sea.falls "$falls"

	# An hour without a fall counts against an earlier one, and what comes after it is not
	# blamed on this. Nor is an empty battery: the drivers hold the clocks down by then.
	n=0
	while [ $n -lt 120 ]; do
		sleep 30
		n=$((n + 1))
		[ "$(number "$(cat $battery)")" -ge 8 ] || break
	done
	[ $n -lt 120 ] || [ $falls -eq 0 ] || falls=$((falls - 1))
	keep
	;;
tuned)
	# a regular way down
	recall
	[ "$running" != "$(cat /proc/sys/kernel/random/boot_id)" ] || keep
	;;
esac
exit 0
