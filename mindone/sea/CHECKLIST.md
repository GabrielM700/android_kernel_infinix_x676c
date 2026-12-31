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
| Tela e GPU | parte | mais fluida na android22; o blur do sistema ainda pesa. Na android26 ainda pisca às vezes ao trocar 60/90 Hz: os três comandos do painel mal cabem na pausa de 91 µs dos 90 Hz e o último podia cair no quadro seguinte. A android27 manda os dois primeiros antes da imagem, como o 4.19; espera teste |
| Toque | ok | dois toques para acender: android21 |
| Recovery | não | a imagem de teste troca o recovery pelo coletor de log, de propósito |
| Bateria (porcentagem) | parte | lê o medidor do PMIC; comparar com a 6.6 no mesmo dia |
| Temperaturas | ok | android21 |
| Vibração | ok | android11 |
| Criptografia de /data | parte | passou no emulador; falta o teste de dados reais no aparelho. A android27 também confere a criptografia feita pelo controlador do UFS, espera teste |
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
| Drivers do fabricante | ok | baixo consumo (mtk-lpm): android25; bomba de carga (33 W): android26 |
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
| Digital e bloqueio de tela | parte | causa achada no log da android26: o sistema seguro usa os números 0x55 a 0x59 no `/dev/rpmb0`, e o driver só conhecia os do 4.19 (5 a 9). Corrigido. Só dá para testar com os dados reais: com `/data` vazio, gravar apagaria o registro do PIN real |
| Reiniciar e desligar pela ROM | parte | android22: o pedido chega ao firmware com o destino certo; falta o relato de cada destino |
| Carga de 18 W (9 V) | ok | android23: USB PD a 9 V e 2 A, 2,5 A na bateria, 39 a 41 graus |
| Carga de 33 W | ok | android26 |
| Suspensão | parte | android26: dorme e acorda, mas raso. O chip de Wi-Fi acordava o processador 30 µs depois, e os relógios do USB, de quatro portas SPI e do DSP de áudio ficavam ligados (oscilador desligado em 0 % do tempo; na 6.6, 96 %). Corrigido na android27, espera teste |
| SELinux enforcing | ok | android25: ligado aos 6 s, o Android abre e a ROM não reclama |
| Gravar em /data | não | depois do teste de dados reais e do teste de escrita (8 MiB no meio de `expdb`, que devolve o que havia lá), os dois na android27 |
| OTG | ok | mouse: android22; pendrive: android26 |
| USB com o PC e tela apagada | parte | android26: o celular dormia e a unidade LOG sumia e voltava. A android27 fica acordada enquanto o PC usa a porta, como a 6.6; espera teste |
| Levantar para acordar | ok | android26, com a mesma lógica do 4.19 da Xiaomi |
| Ciclos da bateria | ok | android26 |
| Carregando desligado | ok | android26: o botão acende a tela. Na 4.19 e na 6.6 o defeito continua |
| Rádio FM | parte | driver portado; a ROM não traz aplicativo nem biblioteca de rádio |

## Depois, quando for pedido

- Vendor só de 64 bits. Depende de trocar o serviço de vídeo `v3avpud`, que é de 32 bits.
