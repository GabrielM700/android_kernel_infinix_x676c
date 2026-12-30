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
| Tela e GPU | ok | fluidez: GED ajustado na android21, espera teste |
| Toque | ok | dois toques para acender (dt2w) ainda não |
| Recovery | não | a imagem de teste troca o recovery pelo coletor de log, de propósito |
| Bateria (porcentagem) | parte | lê o medidor do PMIC; comparar com a 6.6 no mesmo dia |
| Temperaturas | parte | dois sensores liam 74 °C com o celular a 40 °C; corrigido na android21 |
| Vibração | ok | android11 |
| Criptografia de /data | parte | passou no emulador; falta a imagem de dados reais no aparelho |
| Codecs por software | ok | android14 |
| Codecs por hardware | parte | entram na android21 |
| Som | ok | alto-falante, Bluetooth, Dolby (android14) e fone com fio (android19) |
| NFC | n/a | a vendor só o liga na versão ksrl; o driver st21nfc está pronto |
| Widevine | não | o serviço inicia; nível L1 não testado |
| Câmera | parte | android20: abre e grava; a foto travava (corrigido na android21); EIS não |
| Bluetooth | ok | android14; ligar e desligar na android20 |
| Ligação e fone de ouvido | não | sem relato de uma ligação completa |
| VoLTE | não | IMS registrado; ligação não testada |
| SMS | não | não testado |
| init_boot e root | n/a | o aparelho usa boot v3, com o ramdisk no boot.img; root fica para a imagem diária |
| fpsgo | não | não portado; sem o framework da MediaTek ele não recebe os quadros |
| Drivers do fabricante | parte | faltam os do carregamento de 33 W |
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
| Digital e bloqueio de tela | parte | não deixava criar PIN; corrigido na android21 |
| Reiniciar e desligar pela ROM | parte | trava da própria imagem de teste; corrigido na android21 |
| Carga de 18 W (9 V) | parte | o carregador não era reconhecido; corrigido na android21 |
| Carga de 33 W | não | |
| Suspensão | não | recusada enquanto for imagem de teste |
| SELinux enforcing | não | regras da vendor prontas; ligar depois do teste de dados reais |
| Gravar em /data | não | depois do teste de dados reais |
| OTG, rádio FM | não | |

## Depois, quando for pedido

- Vendor só de 64 bits. Depende de trocar o serviço de vídeo `v3avpud`, que é de 32 bits.
