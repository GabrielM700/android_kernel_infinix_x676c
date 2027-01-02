#!/system/bin/sh
# Sobe a A76 e a GPU degrau por degrau na 6.18 turbo e anota o clock REAL de cada um.
# Uso, como root e com a tela ligada:  sh oc-teste.sh cpu   |   sh oc-teste.sh gpu
#   sh oc-teste.sh lento [mV]   prende os nucleos nos degraus de descanso (A55 300, A76 500, CCI 400)
#                               e confere contas, de 600 mV ate essa tensao (575)
# A CPU vai a 2060 e a GPU a 1004, o chip recusa mais (ver README).
# Nada fica gravado: no fim os limites voltam ao que eram antes do teste.
R=${RAIZ:-}
LOG=${LOG:-/sdcard/oc-teste.txt}
SEG=${SEG:-30}
MAXTEMP=${MAXTEMP:-80000}
P0=$R/sys/devices/system/cpu/cpufreq/policy0
P6=$R/sys/devices/system/cpu/cpufreq/policy6
CP=$R/sys/module/sea_cpufreq/parameters
GP=$R/sys/module/mtk_gpufreq_mt6781/parameters
FIX=$R/proc/gpufreqv2/fix_target_opp_index
T=${TMP:-/data/local/tmp}

diz() { echo "$*"; echo "$*" >> "$LOG"; sync; }

temp() { # a zona mais quente entre CPU e GPU, em milesimos de grau
	m=0
	for z in "$R"/sys/class/thermal/thermal_zone*; do
		case $(cat "$z/type" 2>/dev/null) in cpu*|gpu*|mtktscpu) ;; *) continue ;; esac
		t=$(cat "$z/temp" 2>/dev/null) || continue
		[ "${t:-0}" -gt "$m" ] && m=$t
	done
	echo "$m"
}

campo() { echo "$1" | tr ' ' '\n' | sed -n "s/^$2=//p"; }

solta() {
	[ -n "$PIDS" ] && kill $PIDS 2>/dev/null
	PIDS=
	if [ "$QUAL" = lento ]; then
		echo "$MAX0" > "$P0/scaling_max_freq"
		echo "$MAX6" > "$P6/scaling_max_freq"
		echo "$MV0" > "$CP/low_mv"
		echo "$LIGADO0" > "$CP/low_steps"
	elif [ "$QUAL" = cpu ]; then
		echo "$MIN0" > "$P6/scaling_min_freq"
		echo "$MAX0" > "$P6/scaling_max_freq"
		echo "$LIM0" > "$CP/a76_max_khz"
		echo "$IMAX0" > "$CP/imax"
	else
		echo -1 > "$FIX"
		echo "$LIM0" > "$GP/max_khz"
	fi
}

esfria() {
	n=0
	while [ "$(temp)" -gt 60000 ] && [ $n -lt 60 ]; do sleep 2; n=$((n + 1)); done
}

conta() { # repete a mesma conta; um resultado diferente e erro de calculo
	while :; do
		s=$(sha256sum < "$T/oc.dat")
		[ "$s" = "$CERTO" ] || { echo erro > "$T/oc.erro"; return; }
	done
}

cpu() {
	[ -e "$P6/real_clock" ] || { echo "Este kernel nao tem o patch de OC da CPU."; exit 1; }
	LIM0=$(cat "$CP/a76_max_khz"); MAX0=$(cat "$P6/cpuinfo_max_freq"); MIN0=$(cat "$P6/scaling_min_freq"); IMAX0=$(campo "$(cat "$P6/real_clock")" imax)
	dd if=/dev/urandom of="$T/oc.dat" bs=65536 count=64 2>/dev/null
	CERTO=$(sha256sum < "$T/oc.dat")
	for f in 2060; do
		[ $f -le "$ATE" ] || break
		esfria
		diz "== A76 $f MHz"
		rm -f "$T/oc.erro"
		echo ${f}000 > "$CP/a76_max_khz"
		echo ${f}000 > "$P6/scaling_max_freq"
		echo ${f}000 > "$P6/scaling_min_freq"
		(conta) & PIDS=$!
		taskset -p 40 $PIDS >/dev/null 2>&1
		(conta) & x=$!
		taskset -p 80 $x >/dev/null 2>&1
		PIDS="$PIDS $x"
		n=0; quente=
		while [ $n -lt "$SEG" ]; do
			sleep 2; n=$((n + 2))
			l=$(cat "$P6/real_clock"); q=$(temp)
			[ "$q" -ge "$MAXTEMP" ] && { quente=1; break; }
			[ -e "$T/oc.erro" ] && break
		done
		diz "   $l temp=$((q / 1000))"
		real=$(campo "$l" real)
		if [ -e "$T/oc.erro" ]; then diz "   ERRO DE CALCULO: falta tensao neste degrau. Paro aqui."; break; fi
		if [ -n "$quente" ]; then diz "   Passou de $((MAXTEMP / 1000)) graus. Paro aqui."; break; fi
		if [ "${real:-0}" -lt $((f * 95 / 100)) ]; then
			diz "   NAO PEGOU: pediu $f, rodou a $real. Repito sem o limitador de corrente:"
			echo 0 > "$CP/imax"; sleep 3
			diz "   $(cat "$P6/real_clock")"
			echo "$IMAX0" > "$CP/imax"
			break
		fi
		diz "   ok: rodou a $real MHz por ${n}s sem erro"
		kill $PIDS 2>/dev/null; PIDS=
		echo "$MIN0" > "$P6/scaling_min_freq"
	done
}

lento() {
	[ -e "$CP/low_steps" ] || { echo "Este kernel nao tem os degraus de descanso."; exit 1; }
	MAX0=$(cat "$P0/scaling_max_freq"); MAX6=$(cat "$P6/scaling_max_freq")
	MV0=$(cat "$CP/low_mv"); LIGADO0=$(cat "$CP/low_steps")
	dd if=/dev/urandom of="$T/oc.dat" bs=65536 count=64 2>/dev/null
	CERTO=$(sha256sum < "$T/oc.dat")
	echo "O celular fica lento durante o teste. Se ele cair, a tensao nao serve: sea lento 600"
	for f in 600 587 575 562 550; do
		[ $f -ge "$ATE" ] || break
		diz "== descanso com $f mV"
		rm -f "$T/oc.erro"
		echo $f > "$CP/low_mv"; echo 1 > "$CP/low_steps"
		echo 300000 > "$P0/scaling_max_freq"; echo 500000 > "$P6/scaling_max_freq"
		PIDS=
		for m in 01 02 04 08 10 20 40 80; do
			(conta) & x=$!
			taskset -p $m $x >/dev/null 2>&1
			PIDS="$PIDS $x"
		done
		sleep "$SEG"
		diz "   A55: $(cat "$P0/real_clock")"
		diz "   A76: $(cat "$P6/real_clock")"
		kill $PIDS 2>/dev/null; PIDS=
		if [ -e "$T/oc.erro" ]; then diz "   ERRO DE CALCULO: falta tensao. Paro aqui."; break; fi
		diz "   ok: ${SEG}s sem erro"
	done
}

gpu() {
	[ -e "$GP/max_khz" ] || { echo "Este kernel nao tem o patch de OC da GPU."; exit 1; }
	LIM0=$(cat "$GP/max_khz")
	echo "Deixe algo animado na tela (um jogo ou video em janela) durante o teste."
	for f in 950 1004; do
		[ $f -le "$ATE" ] || break
		esfria
		diz "== GPU $f MHz"
		i=$(sed -n "s/^\[0*\([0-9][0-9]*\)\] freq: *${f}000.*/\1/p" "${FIX%/*}/gpu_working_opp_table" | head -n 1)
		[ -n "$i" ] || { diz "   este driver nao tem esse degrau"; continue; }
		echo ${f}000 > "$GP/max_khz"
		echo "$i" > "$FIX"
		n=0; l=off; bom=; quente=
		while [ $n -lt "$SEG" ]; do
			sleep 1; n=$((n + 1)); k=0
			while [ $k -lt 20 ]; do l=$(cat "$GP/status"); [ "$l" != off ] && { bom=$l; break; }; k=$((k + 1)); done
			q=$(temp); [ "$q" -ge "$MAXTEMP" ] && { quente=1; break; }
		done
		diz "   ${bom:-a GPU ficou desligada o tempo todo: faltou animacao na tela} temp=$((q / 1000))"
		[ -n "$quente" ] && { diz "   Passou de $((MAXTEMP / 1000)) graus. Paro aqui."; break; }
	done
}

[ "$(id -u)" = 0 ] || [ -n "$R" ] || { echo "Rode como root (su)."; exit 1; }
QUAL=$1
ATE=$2
[ -n "$ATE" ] || { ATE=2060; [ "$QUAL" != lento ] || ATE=575; }
case $QUAL in cpu|gpu|lento) ;; *) echo "Uso: sh oc-teste.sh cpu | gpu | lento"; exit 1 ;; esac
trap 'solta; exit 1' INT TERM HUP
diz "#### $(date) $QUAL $(uname -r)"
$QUAL
solta
diz "#### fim, tudo de volta ao normal. Relatorio em $LOG"
