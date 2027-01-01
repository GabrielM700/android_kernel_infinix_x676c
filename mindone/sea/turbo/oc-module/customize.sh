# so para a turbo-root do Redmi Note 12S
[ -e /sys/module/sea_cpufreq/parameters/a76_max_khz ] || ui_print "! A kernel de agora nao tem o OC. Grave a turbo-root nova antes; ate la o modulo nao faz nada."
set_perm "$MODPATH/service.sh" 0 0 0755
set_perm "$MODPATH/oc-teste.sh" 0 0 0755
ui_print "- Reinicie. O OC liga 30 s depois que o Android abre."
ui_print "- Registro: /data/adb/modules/sea_oc_turbo/oc.log"
