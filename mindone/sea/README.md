# Redmi Note 12S (sea/ocean, MT6781) bring-up

Nothing here has been booted on hardware. Do not flash.

## Done
- `modules/pinctrl_mt6781`: forward port of Xiaomi's 4.19 pinctrl driver
  (sea-t-oss). Compile-tested only, against this tree with clang 18, without
  symbol resolution. Kleaf DDK target added but not built.

## Pending
- DRV_EH (extra drive strength on I2C pins) is not ported.
- Device tree: 6.18 pinctrl-paris expects the EINT registers as an extra
  `reg`/`reg-names` entry plus `interrupts` on the pinctrl node. The stock DTB
  uses a separate node (`apirq@1000b000`, reg 0x1000b000 size 0x1000,
  GIC SPI 186 level high) referenced by `mediatek,eint`.
- EINT debounce table and port mask need checking on hardware.
- Clocks, power domains, PMIC, UFS, USB.
