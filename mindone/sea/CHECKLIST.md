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
| Tela e GPU | ok | a piscada ao trocar 60/90 Hz sumiu na android27; o blur do sistema ainda pesa |
| Toque | ok | dois toques para acender: android21 |
| Recovery | parte | as imagens diárias levam a OrangeFox. No emulador ela abre; no aparelho fica reiniciando, também só com os módulos do começo. Agora guarda o registro na partição rescue e, depois de quatro tentativas, deixa o Android ligar |
| Bateria (porcentagem) | parte | lê o medidor do PMIC; comparar com a 6.6 no mesmo dia |
| Temperaturas | ok | android21 |
| Vibração | ok | android11 |
| Criptografia de /data | ok | dados reais abertos com o PIN na android27 e na android28 |
| Codecs por software | ok | android14 |
| Codecs por hardware | parte | o serviço da vendor roda na android22; falta ver no log um vídeo decodificado por ele |
| Som | ok | alto-falante, Bluetooth, Dolby (android14) e fone com fio (android19) |
| NFC | n/a | a vendor só o liga na versão ksrl; o driver st21nfc está pronto |
| Widevine | não | o serviço inicia; nível L1 não testado |
| Câmera | parte | foto e vídeo: android21. Depois de apagar a tela não abria mais, e com ela iam o reconhecimento facial e a estabilização: um relógio que não existe neste chip impedia religar a ponte entre os blocos de imagem. Corrigido, espera teste. EIS não, e também não na 6.6 nem na 4.19: a estabilização da vendor (Vidhance) vem desligada no build.prop e a biblioteca confere uma licença |
| Bluetooth | ok | android14; ligar e desligar na android20 |
| Ligação e fone de ouvido | ok | áudio nos dois lados confirmado na turbo-root. A 6.18 recusava abrir o canal de voz antes de a rota estar pronta |
| VoLTE | parte | IMS registrado; uma chamada recebida na android22; mesmo canal de voz da linha de cima, que agora funciona |
| Ligação com fone Bluetooth | parte | muda: faltava o driver `mtk-btcvsd`, e sem ele o serviço de som caía 23 vezes seguidas. Incluído, falta o aparelho |
| Voltagem, CCI, modo da GPU | parte | ajustáveis com o celular ligado, também nos caminhos da 6.6; no emulador ok |
| SMS | não | não testado |
| init_boot e root | n/a | o aparelho usa boot v3, com o ramdisk no boot.img; root vai no kernel turbo, não na primeira imagem diária |
| fpsgo | n/a | sem a libgui da MediaTek ele não recebe os quadros, nem na 6.6 com ROM AOSP. No lugar: `sea_frame`, que os recebe pela biblioteca da GPU. Simulado no emulador, falta o aparelho |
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
| Digital e bloqueio de tela | ok | com os dados reais, android27 |
| Reiniciar e desligar pela ROM | parte | na terceira diária "bootloader" caía no Android: o bootloader via a anotação de uma falha antiga, desligava tudo pelo PMIC e perdia o destino. `sea-bootinfo` limpa a anotação, como a 6.6; falta ver no aparelho |
| Carga de 18 W (9 V) | ok | android23: USB PD a 9 V e 2 A, 2,5 A na bateria, 39 a 41 graus |
| Carga de 33 W | ok | android26 |
| Suspensão | ok | 77 % de 5 minutos com a tela apagada, no uso diário. Com o modo bolso ou a tela sempre ativa o sensor de proximidade por ultrassom segura o processador |
| Porcentagem da bateria | parte | acreditava no valor guardado e não corrigia; mostrava 15 % com perto de 4 %. Refeita; simulada com 400 baterias, falta o aparelho |
| Proteção de bateria fraca | parte | a da 6.6 não carregava na 6.18: com a bateria no fim um pico de consumo apagava o celular. Feita uma própria, falta o aparelho |
| sugov_ext, HMP, híbrido | parte | módulos em `sched/`; no emulador ok |
| WALT | parte | o da Qualcomm para a 6.18, a pedido e experimental. O governador `walt` aparece nos aplicativos desde o boot (`walt_door.ko`, no módulo KernelSU); escolhê-lo carrega o agendador. Falta o aparelho |
| EIS em outros aplicativos | parte | a vendor só oferecia "desligado" na lista da câmera; corrigido na vendor, falta o aparelho |
| SELinux enforcing | ok | android25: ligado aos 6 s, o Android abre e a ROM não reclama |
| Gravar em /data | parte | o teste de escrita e as gravações do sistema seguro passaram na android27. A ida e volta 6.6 → 6.18 → 6.6 de um /data com criptografia, compressão e corte de energia passou no emulador. A imagem diária é a primeira que grava de verdade; espera teste |
| OTG | ok | mouse: android22; pendrive: android26 |
| USB com o PC e tela apagada | parte | corrigido na android27, falta o relato |
| Levantar para acordar | ok | android26, com a mesma lógica do 4.19 da Xiaomi |
| Ciclos da bateria | ok | android26 |
| USB sem cabo | parte | o Android seguia mostrando um computador conectado, porque o PHY é mantido com sessão válida. Agora o driver avisa quando o cabo sai; continuou no aparelho; agora também vale quando o barramento está parado e o carregador não vê cabo. Espera teste |
| Carregando desligado | ok | android26: o botão acende a tela. Na 4.19 e na 6.6 o defeito continua |
| Rádio FM | parte | driver portado; a ROM não traz aplicativo nem biblioteca de rádio |

| Reconhecimento facial | parte | android27: não reconheceu. O detector de rosto da câmera (`/dev/camera-fdvt`) não existia, e cada abertura da câmera ficava 2 s parada. Corrigido na imagem diária, espera teste, com luz no rosto |
| Reinício da interface | parte | visto uma vez na android27 com os dados reais: o serviço de vídeo caía por falta do `v3avpud`. Corrigido na imagem diária, espera teste |
| zram | ok | 4 GB. Não ativava porque o módulo carregava enquanto o Android ainda criava os outros dispositivos; agora carrega no primeiro estágio. Confirmado no aparelho |
| Imagens diárias | parte | a terceira no aparelho, com dados reais: o PIN abre e o botão power reinicia. Aberto: ruído (sensor de proximidade por ultrassom) e piscada ao ligar e desligar a tela |
| Reiniciar segurando o power | ok | android28. Na primeira diária não funcionava: o driver desligava a função do chip de energia |
| Reiniciar sozinho se travar | parte | na primeira diária o celular travou e não voltou, causa ainda desconhecida. Agora reinicia: processador travado 31 s, driver ao dormir ou acordar 25 s, tarefa parada 12 a 24 min, crash na hora. Passou no emulador; no aparelho falta ver |

## Depois, quando for pedido

- Vendor só de 64 bits. Depende de trocar o serviço de vídeo `v3avpud`, que é de 32 bits.
