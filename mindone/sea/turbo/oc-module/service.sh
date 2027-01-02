#!/system/bin/sh
# Liga o OC da turbo-root depois que o Android abriu. Se o celular travar ou reiniciar com o OC
# ligado, na vez seguinte a GPU fica 50 MHz abaixo.
MODDIR=${0%/*}
CPU=/sys/module/sea_cpufreq/parameters/a76_max_khz
GPU=/sys/module/mtk_gpufreq_mt6781/parameters/max_khz
ESTADO=$MODDIR/estado
LOG=$MODDIR/oc.log

diz() { echo "$(date '+%d/%m %H:%M:%S') $*" >> "$LOG"; }

# so as ultimas linhas
[ -f "$LOG" ] && tail -n 60 "$LOG" > "$LOG.n" && mv "$LOG.n" "$LOG"

# o comando "sea" para o Termux e outros terminais
[ -d /data/adb/ksu/bin ] && ln -sf "$MODDIR/sea" /data/adb/ksu/bin/sea
# a vendor nova conta as quedas e cuida do agendador; o OC vem depois dela
if grep -qs sea_tune /vendor/etc/init/init.sea618.rc; then
	setprop persist.vendor.sea.oc 0
	until [ -n "$(getprop vendor.sea.falls)" ]; do sleep 3; done
	sleep 15
	diz "$(sh "$MODDIR/sea" pstore)"
	diz "$(sh "$MODDIR/sea" liga)"
	# depois de uma queda a vendor troca o WALT por EAS sozinha; se a culpa nao foi dele, volta
	if [ "$(getprop persist.vendor.sea.sched)" = walt ] && [ ! -d /sys/module/sched_walt ]; then
		diz "$(sh "$MODDIR/sea" sched walt)"
	fi
	sh "$MODDIR/sea" porta >> "$LOG" 2>&1 &
	sh "$MODDIR/sea" sobe >> "$LOG" 2>/dev/null &
	exit 0
fi

if [ ! -w "$CPU" ] || [ ! -w "$GPU" ]; then
	diz "este kernel ($(uname -r)) nao tem o OC; nada feito"
	exit 0
fi

until [ "$(getprop sys.boot_completed)" = 1 ]; do sleep 3; done
sleep 30

falhas=0
[ -f "$ESTADO" ] && . "$ESTADO"
# "rodando" ainda escrito = o celular caiu com o OC ligado, sem passar pelo desligamento
if [ "$rodando" = 1 ]; then
	falhas=$((falhas + 1))
	diz "o celular caiu com o OC ligado (vez $falhas)"
fi

case $falhas in
0) cpu=2050000; gpu=1100000 ;;
1) cpu=2050000; gpu=1000000 ;;
*) cpu=2050000; gpu=950000 ;;
esac
# valores seus: crie o arquivo "valores" nesta pasta, com gpu=...
[ -f "$MODDIR/valores" ] && [ "$falhas" -lt 2 ] && . "$MODDIR/valores"

if [ "$falhas" -ge 2 ]; then
	printf 'falhas=%s\nrodando=0\n' "$falhas" > "$ESTADO"
	diz "OC desligado depois de $falhas quedas. Apague $ESTADO para tentar de novo"
	exit 0
fi

printf 'falhas=%s\nrodando=1\n' "$falhas" > "$ESTADO"
sync
echo "$cpu" > "$CPU" && diz "A76 ate $(cat "$CPU") kHz"
sleep 2
echo "$gpu" > "$GPU" && diz "GPU ate $(cat "$GPU") kHz"
sleep 20
diz "A76: $(cat /sys/devices/system/cpu/cpufreq/policy6/real_clock 2>/dev/null)"
diz "GPU: $(cat /sys/module/mtk_gpufreq_mt6781/parameters/status 2>/dev/null)"

# Um desligamento normal nao conta como queda: o Android avisa antes de comecar. Depois de uma
# hora sem cair tambem nao, dai em diante um reinicio pode ser de outra coisa.
limpo() { printf 'falhas=%s\nrodando=0\n' "$falhas" > "$ESTADO"; sync; }
trap 'limpo; exit 0' TERM HUP INT
n=0
while [ $n -lt 1200 ]; do
	[ -n "$(getprop sys.shutdown.requested)$(getprop sys.powerctl)" ] && break
	sleep 3
	n=$((n + 1))
done
limpo
