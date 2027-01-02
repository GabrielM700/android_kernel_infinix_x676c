for f in service.sh action.sh sea oc-teste.sh; do set_perm "$MODPATH/$f" 0 0 0755; done
# o da versao antiga marcaria o proximo reinicio como queda
for p in $(pgrep -f 'sea_oc_turbo/sea (sobe|porta)'); do kill $p; done
if grep -qs sea_tune /vendor/etc/init/init.sea618.rc; then
	# sem isto a vendor subiria o clock no boot, antes do modulo
	setprop persist.vendor.sea.oc 0
	setprop ctl.stop sea_tune
	rm -f /data/vendor/sea/state
	# os outros ajustes ficam; o OC recomeca, e o WALT, que levou a culpa das quedas da GPU, volta
	if [ -f /data/adb/sea-oc.conf ]; then
		! grep -q '^walt_caiu=1' /data/adb/sea-oc.conf || setprop persist.vendor.sea.sched walt
		sed -i '/^\(ligado\|gpu\|gpu_ok\|gpu_teto\|seguidas\|subir\|cpu\|cpu_ok\|cpu_teto\|walt_caiu\)=/d' /data/adb/sea-oc.conf
	fi
	# e ja agora, sem esperar o reinicio
	sh "$MODPATH/sea" liga
fi
ui_print "- GPU: sobe de 1000 a 1250 MHz, 50 a cada 30 segundos de jogo no limite."
ui_print "  Acima de 1000 so com o vendor_boot novo. Direto: su -c sea oc 1250"
ui_print "- CPU: 2400 MHz, com o odm_dlkm novo. Voltar: su -c sea cpu 2050"
ui_print "- Ajustes com botoes: toque em abrir neste modulo. Comando: su -c sea"
