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
| Tela e GPU | ok | o ajuste de fluidez não tinha entrado na android21 e o piso de frequência era recusado; os dois entram na android22 |
| Toque | ok | dois toques para acender: android21 |
| Recovery | não | a imagem de teste troca o recovery pelo coletor de log, de propósito |
| Bateria (porcentagem) | parte | lê o medidor do PMIC; comparar com a 6.6 no mesmo dia |
| Temperaturas | ok | android21 |
| Vibração | ok | android11 |
| Criptografia de /data | parte | passou no emulador; falta a imagem de dados reais no aparelho |
| Codecs por software | ok | android14 |
| Codecs por hardware | parte | falharam na android21 (estrutura de tamanho diferente do serviço da vendor); corrigido na android22, espera teste |
| Som | ok | alto-falante, Bluetooth, Dolby (android14) e fone com fio (android19) |
| NFC | n/a | a vendor só o liga na versão ksrl; o driver st21nfc está pronto |
| Widevine | não | o serviço inicia; nível L1 não testado |
| Câmera | parte | foto e vídeo: android21. EIS não, e também não na 6.6 nem na 4.19: a estabilização da vendor (Vidhance) vem desligada no build.prop e a biblioteca confere uma licença |
| Bluetooth | ok | android14; ligar e desligar na android20 |
| Ligação e fone de ouvido | não | sem relato de uma ligação completa |
| VoLTE | não | IMS registrado; ligação não testada |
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
| Digital e bloqueio de tela | não | ainda falha na android21; causa não encontrada, a android22 tenta um PIN sozinha e anota cada passo |
| Reiniciar e desligar pela ROM | parte | reiniciar: android21; para bootloader voltava normal; corrigido na android22, espera teste |
| Carga de 18 W (9 V) | parte | causa achada na android21 (chave dos fios D+/D-); corrigido na android22, espera teste |
| Carga de 33 W | não | só depois que a de 18 W for vista no log |
| Suspensão | parte | a android22 ensaia perto do minuto 28; dormir de verdade ainda não |
| SELinux enforcing | parte | a android22 liga aos 10 minutos, espera teste |
| Gravar em /data | não | depois do teste de dados reais |
| OTG | parte | driver do chip USB-C pronto, espera teste na android22 |
| Rádio FM | parte | driver portado; a ROM não traz aplicativo nem biblioteca de rádio |

## Depois, quando for pedido

- Vendor só de 64 bits. Depende de trocar o serviço de vídeo `v3avpud`, que é de 32 bits.
