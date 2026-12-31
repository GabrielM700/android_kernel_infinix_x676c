#!/vendor/bin/sh
# Redmi Note 12S on kernel 6.18, see init.sea618.rc. Its modules are in /odm_dlkm, so that
# those of kernel 6.6 can stay where they are; on that kernel nothing here does anything.
PATH=/vendor/bin
case "$(uname -r)" in
6.18.*) ;;
*) exit 0 ;;
esac

modules=/odm_dlkm/lib/modules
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
esac
exit 0
