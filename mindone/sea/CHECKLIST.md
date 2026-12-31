# Kernel 6.18 no Redmi Note 12S (sea): o que falta

Base: a lista de progresso do InverseCrown (6.12). Cada linha diz o que foi visto no
aparelho, em qual imagem, e o que ainda não foi. Só vira "ok" o que alguém testou no
aparelho; compilar ou passar no emulador não basta.

ok = testado no aparelho · parte = funciona em parte, ou a correção espera teste ·
não = falta fazer · n/a = não existe neste aparelho

## Da lista de referência

| Item | Estado | Observação |
|---|---|---|
| Modem | ok | android17: registra e chega ao IMS |
| Tela e GPU | ok | mais fluida na android22; o blur do sistema ainda pesa |
| Toque | ok | dois toques para acender: android21 |
| Recovery | não | a imagem de teste troca o recovery pelo coletor de log, de propósito |
| Bateria (porcentagem) | parte | lê o medidor do PMIC; comparar com a 6.6 no mesmo dia |
| Temperaturas | ok | android21 |
| Vibração | ok | android11 |
| Criptografia de /data | parte | passou no emulador; falta o teste de dados reais no aparelho (tirar a senha na 6.6 antes) |
| Codecs por software | ok | android14 |
| Codecs por hardware | parte | o serviço da vendor roda na android22; falta ver no log um vídeo decodificado por ele |
| Som | ok | alto-falante, Bluetooth, Dolby (android14) e fone com fio (android19) |
| NFC | n/a | a vendor só o liga na versão ksrl; o driver st21nfc está pronto |
| Widevine | não | o serviço inicia; nível L1 não testado |
| Câmera | parte | foto e vídeo: android21. EIS não, e também não na 6.6 nem na 4.19: a estabilização da vendor (Vidhance) vem desligada no build.prop e a biblioteca confere uma licença |
| Bluetooth | ok | android14; ligar e desligar na android20 |
| Ligação e fone de ouvido | parte | android22: a chamada entra, sem som nos dois lados. Causa achada (o canal de voz não iniciava) e corrigida na android24, espera teste |
| VoLTE | parte | IMS registrado; uma chamada recebida na android22; som corrigido na android24 |
| SMS | não | não testado |
| init_boot e root | n/a | o aparelho usa boot v3, com o ramdisk no boot.img; root fica para a imagem diária |
| fpsgo | não | não portado; sem o framework da MediaTek ele não recebe os quadros |
| Drivers do fabricante | parte | falta o da bomba de carga de 33 W |
| Android 17 só 64 bits | ok | |
| Processos de 32 bits | ok | o serviço de vídeo da vendor é de 32 bits e roda |

## Do sea, fora daquela lista

| Item | Estado | Observação |
|---|---|---|
| Wi-Fi e hotspot | ok | android12 |
| GPS | parte | posição no mapa vista na android14 |
| Rotação e brilho automático | ok | android17 |
| Proximidade | ok | android20, com a biblioteca corrigida |
| Cartão SD | ok | android20 |
| Digital e bloqueio de tela | não | causa achada: falta a memória protegida (RPMB). A android24 só lê e anota; no aparelho, `/data/vendor/thh` e `persist/rpmb` estão vazios, então os registros ficam só ali |
| Reiniciar e desligar pela ROM | parte | android22: o pedido chega ao firmware com o destino certo; falta o relato de cada destino |
| Carga de 18 W (9 V) | parte | android22: carrega às vezes, devagar ou em loop. Quatro causas corrigidas na android24, espera teste |
| Carga de 33 W | não | só depois que a de 18 W for vista no log |
| Suspensão | parte | ensaio com todos os aparelhos passou na android22; a android24 dorme de verdade por 20 s |
| SELinux enforcing | parte | android22: ligado aos 10 min, sem falha nova. A android23 ligou cedo demais e não abriu; a android24 liga assim que o Android abre |
| Gravar em /data | não | depois do teste de dados reais, que agora tem ligações e dorme |
| OTG | parte | android22: mouse funciona, pendrive não montava; corrigido na android24 |
| Rádio FM | parte | driver portado; a ROM não traz aplicativo nem biblioteca de rádio |

## Depois, quando for pedido

- Vendor só de 64 bits. Depende de trocar o serviço de vídeo `v3avpud`, que é de 32 bits.
