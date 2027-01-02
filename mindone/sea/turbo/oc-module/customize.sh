for f in service.sh action.sh sea oc-teste.sh; do set_perm "$MODPATH/$f" 0 0 0755; done
# o da versao antiga marcaria o proximo reinicio como queda
for p in $(pgrep -f 'sea_oc_turbo/sea (sobe|porta)'); do kill $p; done
if grep -qs sea_tune /vendor/etc/init/init.sea618.rc; then
	# sem isto a vendor subiria o clock no boot, antes do modulo
	setprop persist.vendor.sea.oc 0
	setprop ctl.stop sea_tune
	rm -f /data/vendor/sea/state
	# os outros ajustes ficam; a GPU recomeca em 1250
	[ ! -f /data/adb/sea-oc.conf ] || sed -i '/^\(ligado\|gpu\|gpu_teto\|seguidas\)=/d' /data/adb/sea-oc.conf
	# e ja agora, sem esperar o reinicio
	sh "$MODPATH/sea" liga
fi
ui_print "- OC so da GPU: agora direto em 1250 MHz. Se o celular cair, ela volta"
ui_print "  50 MHz abaixo. Mudar: su -c sea oc 1100. Desligar: su -c sea oc 0"
ui_print "- Ajustes com botoes: toque em abrir neste modulo. Comando: su -c sea"
