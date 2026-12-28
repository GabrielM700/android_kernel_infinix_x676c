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

## Clocks (`modules/clk_mt6781`)
Compile-tested only. PLLs, top muxes and gate providers from the 4.19 driver.
- Stock "dummy" gates are approximated with CLK_IGNORE_UNUSED (unlike 4.19,
  a consumer can gate them).
- Not ported: clk-mt6781-pg.c (power domains), mipi_26m_en/fmeter helpers,
  apmixed boot-time register writes (AP_PLL_CON3/4/6, forced APLL/ADSPPLL off),
  INFRA_TOPAXI_SI0_CTL write. Add these before trying MFG/display/camera.
- The stock cmdline already has clk_ignore_unused; keep it for bring-up.
- Provider compatibles must be matched in the sea DTS (camsys nodes only have
  generic "mediatek,camsys*" strings).
