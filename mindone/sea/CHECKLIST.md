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
| Tela e GPU | parte | mais fluida na android22; o blur do sistema ainda pesa. As piscadas em linhas sumiram na android25, mas a tela inteira piscava ao trocar 60/90 Hz: o tempo mudava um quadro cedo demais. A android26 segue a ordem do 4.19, espera teste |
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
| Drivers do fabricante | parte | baixo consumo (mtk-lpm) funciona no aparelho (android25); bomba de carga (33 W) corrigida na android26, espera teste |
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
| Digital e bloqueio de tela | não | causa confirmada na android25: o sistema seguro abre `/dev/rpmb0` uma vez, 0,3 s depois de ligar, e o driver só entrava aos 300 s. A android26 carrega antes, só para leitura: com `/data` vazio, gravar apagaria o registro do PIN real |
| Reiniciar e desligar pela ROM | parte | android22: o pedido chega ao firmware com o destino certo; falta o relato de cada destino |
| Carga de 18 W (9 V) | ok | android23: USB PD a 9 V e 2 A, 2,5 A na bateria, 39 a 41 graus |
| Carga de 33 W | parte | android25: o carregador da Xiaomi passou na verificação e ofereceu PPS (11 V, 3 A), mas o driver recusou o chip (SC8551A, sem registradores de alarme). Corrigido na android26, espera teste |
| Suspensão | parte | android25: os núcleos e o bloco inteiro já desligam em uso real. O ensaio parou porque a tela foi ligada no meio e ele não tentava de novo, então o Android não foi liberado para dormir. A android26 continua de onde parou, espera teste |
| SELinux enforcing | ok | android25: ligado aos 6 s, o Android abre e a ROM não reclama |
| Gravar em /data | não | depois do teste de dados reais, que agora tem ligações e dorme |
| OTG | parte | mouse funciona; android25: o pendrive é visto (SanDisk, alta velocidade), mas a leitura falhava por falta de buffer abaixo de 4 GB. Corrigido na android26, espera teste |
| Levantar para acordar | parte | a android26 usa a mesma lógica do 4.19 da Xiaomi: o sensor avisa a cada mudança e o número (1 pegou, 2 largou) chega ao Android; espera teste |
| Ciclos da bateria | parte | a android25 lia o arquivo antigo; a android26 lê `old_fg_data0`, espera teste |
| Carregando desligado | parte | depois da primeira animação a tela acendia com brilho zero (também na 4.19 e na 6.6); corrigido só para a 6.18, espera teste |
| Rádio FM | parte | driver portado; a ROM não traz aplicativo nem biblioteca de rádio |

## Depois, quando for pedido

- Vendor só de 64 bits. Depende de trocar o serviço de vídeo `v3avpud`, que é de 32 bits.
