for f in service.sh action.sh sea oc-teste.sh; do set_perm "$MODPATH/$f" 0 0 0755; done
if grep -qs sea_tune /vendor/etc/init/init.sea618.rc; then
	ui_print "- O OC ja e ligado pela vendor. O modulo traz o comando sea e o diagnostico."
else
	ui_print "- A vendor de agora nao liga o OC sozinha: o modulo faz isso 30 s depois do boot."
fi
ui_print "- Diagnostico: botao de acao do modulo, ou no Termux: su -c sea diag"
