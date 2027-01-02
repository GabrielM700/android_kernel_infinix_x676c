for f in service.sh action.sh sea oc-teste.sh; do set_perm "$MODPATH/$f" 0 0 0755; done
if grep -qs sea_tune /vendor/etc/init/init.sea618.rc; then
	# sem isto a vendor subiria a CPU a 2400 no boot, antes do modulo
	setprop persist.vendor.sea.oc 0
	setprop ctl.stop sea_tune
	rm -f /data/vendor/sea/state
	# e ja agora, sem esperar o reinicio
	sh "$MODPATH/sea" liga
fi
ui_print "- OC: CPU ate 2125 MHz e GPU ate 1250 MHz, ou o que voce ja pediu"
ui_print "- Mudar: su -c sea oc 2200 1250    Desligar: su -c sea oc 0"
ui_print "- Como esta: su -c sea    Diagnostico: botao de acao do modulo"
