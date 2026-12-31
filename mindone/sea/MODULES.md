# Modules of the stock ROM and their 6.18 counterparts

Generated from the module lists of the 6.6 ROM (OS2.0.212.0.VHZMIXM vendor, AOSP
system) and the `lsmod` of a running phone. `mtk/build.sh` writes the 6.18 modules to
`dist/dlkm/{vendor_dlkm,system_dlkm}/lib/modules`: `modules.load` lists what has run on
a phone, `modules.untested` the rest.

**Do not flash these as vendor_dlkm or system_dlkm yet.** The partitions still hold the
6.6 modules that the everyday kernel needs, and the test image does not use them.

| State | vendor_dlkm | system_dlkm | vendor ramdisk |
| --- | ---: | ---: | ---: |
| runs on the phone | 16 | 1 | 35 |
| loads in the test image, function not confirmed | 57 | 0 | 6 |
| in the next test image | 8 | 0 | 0 |
| builds for 6.18, not tried | 53 | 73 | 52 |
| replaced | 9 | 0 | 17 |
| not needed | 25 | 0 | 30 |
| not ported | 41 | 2 | 20 |
| total | 209 | 76 | 160 |

(S) marks system_dlkm, (R) the vendor ramdisk; no mark is vendor_dlkm. *Italics*: not
loaded on the running 6.6 phone either.

## Modem (calls, SMS, mobile data, VoLTE)

Used by: RIL services (`ccci_mdinit`, `ccci_fsd`, `ccci_rpcd`, `mtkfusionrild`, IMS), `/dev/ccci*`. Without them `com.android.phone` restarts all the time.

- **Loads in the test image, function not confirmed** (9): `ccci_auxadc`, `ccci_ccif`, `ccci_dpmaif`, `ccci_fsm_scp`, `ccci_md_all`, `ccci_util_lib`, `ccmni`, `conn_md_drv`, `rps_perf`
- **Not ported** (5): `c2k_usb`, `c2k_usb_f_via_atc`, `c2k_usb_f_via_ets`, `c2k_usb_f_via_modem`, `simtray`

## Wi-Fi, Bluetooth, GPS, FM

Used by: `init.wlan_drv.rc`, `init.bt_drv.rc`, `init.gps_drv.rc` insert these by name.

- **Runs on the phone** (7): `bt_drv_connac1x`, `btif_drv`, `cfg80211`, `rfkill` (S), `wlan_drv_gen4m_6781`, `wmt_chrdev_wifi`, `wmt_drv`
- **Loads in the test image, function not confirmed** (2): `cqhci` (R), `gps_drv_stp`
- **Builds for 6.18, not tried** (10): `bluetooth` (S), `btbcm` (S), `btqca` (S), `connadp`, `fmradio_drv_mt6631_6635`, `hci_uart` (S), `hidp` (S), `nfc` (S), `rfcomm` (S), `st21nfc`
- **Not ported** (2): `mac80211`, `mtk_btcvsd`

## Sensors and SCP

Used by: `android.hardware.sensors` reads `/dev/m_*_misc`; `scp` runs the firmware the sensors hang on.

- **Loads in the test image, function not confirmed** (31): `accel_common`, `accelhub`, `alsps_common`, `alspshub`, `archcounter_timesync`, `baro_common`, `barohub`, `fusion`, `gamerotvechub`, `gmagrotvechub`, `gravityhub`, `gyro_common`, `gyrohub`, `hwmon`, `imgsensor_isp6s_lag`, `linearacchub`, `mag_common`, `maghub`, `orienthub`, `rotatvechub`, `scp`, `sensorHub`, `sensor_list`, `sensor_probe`, `situation`, `situationhub`, `step_counter`, `stepsignhub`, `uncali_acchub`, `uncali_gyrohub`, `uncali_maghub`
- **Builds for 6.18, not tried** (3): `mtk_mbox`, `mtk_rpmsg_mbox`, `mtk_tinysys_ipi`

## Sound, headset, microphones

Used by: `audio.primary.mt6781`. ADSP, voice wake-up and the ultrasound proximity sensor are extras.

- **Runs on the phone** (5): `mt6781_mt6366`, `snd_soc_aw87xxx`, `snd_soc_mt6366`, `snd_soc_mt6781_afe`, `snd_soc_mtk_common`
- **Loads in the test image, function not confirmed** (3): `elliptic_ultrasound`, `mt6358_accdet`, `snd_soc_mtk_scp_ultra`
- **Replaced** (2): `mtk_afe_external` (R) → snd-soc-mtk-common, `mtk_sp_spk_amp` → snd-soc-mtk-common
- **Not needed** (2): `snd_soc_fs1815`, `snd_soc_mt6660`
- `/dev/usip`, a part of `snd_soc_mtk_common` in the stock kernel, is a module of its own: `sea-usip`
- **Not ported** (6): `adsp`, `adsp_legacy`, `audio_ipi`, `mtk_scp_ultra`, `mtk_soc_offload_common`, `snd_soc_audiodsp_common`

## Camera and flash

Used by: `camerahalserver` with `/dev/camera-isp`, `/dev/kd_camera_hw`, `/dev/flashlight`. The sensor drivers of this phone (s5khm2sd, ov64b40, imx471, imx355, gc02m1) are only in the 4.19 sources (MiCode `sea-t-oss`).

- **Loads in the test image, function not confirmed** (10): `camera_dip_isp6s`, `camera_eeprom_isp6s_lag`, `camera_fdvt_isp51_v1`, `camera_isp`, `camera_mem`, `camera_mfb_isp6s`, `camera_rsc_isp6s_v1`, `flashlight`, `mainaf`, `mdp_drv_mt6781`
- **Builds for 6.18, not tried** (5): `cam_qos`, `main2af`, `main3af`, `sub2af`, `subaf`
- **Not needed** (1): `leds_mt6370_flash`
- **Not ported** (1): `v4l2_flash_led_class`

## Video codecs, JPEG, protected video

Used by: `android.hardware.media.c2-mediatek` with `/dev/vcu` and `/dev/video*`. Until then Android decodes in software. The secure heap needs the GenieZone/Trusty parts.

- **Runs on the phone** (1): `system_heap` (R)
- **Loads in the test image, function not confirmed** (1): `mtk_jpeg`
- **Builds for 6.18, not tried** (3): `cmdq_sec_drv`, `iommu_gz`, `widevine_driver`
- **In the next test image** (4): `mtk_vcodec_common`, `mtk_vcodec_dec_v1`, `mtk_vcodec_enc_v1`, `mtk_vcu`
- **Not needed** (1): `mtk_heap_debug`
- **Not ported** (3): `mtk_disp_sec`, `mtk_sec_heap`, `trusted_mem`

## Display and touch

Used by: `composer@2.3`, surfaceflinger.

- **Runs on the phone** (15): `cmdq_platform_mt6781` (R), `leds_mtk` (R), `leds_mtk_disp` (R), `mediatek_drm` (R), `mtk_cmdq_drv_ext` (R), `mtk_disp_notify` (R), `mtk_icc_core` (R), `mtk_iommu` (R), `mtk_mml` (R), `mtk_panel_ext` (R), `mtk_pwm`, `mtk_scpsys` (R), `mtk_scpsys_mt6781` (R), `mtk_smi` (R), `mtk_sync` (R)
- **Loads in the test image, function not confirmed** (1): `cmdq_helper_inf` (R)
- **Builds for 6.18, not tried** (14): `cmdq_test`, `mmprofile` (R), `mmqos_common` (R), `mmqos_mt6781` (R), `mmqos_wrapper` (R), `mtk_composite`, `mtk_ioctl_touch_boost`, `mtk_iommu_util` (R), `mtk_mmdvfs` (R), `mtk_mmdvfs_debug` (R), `mtk_mmdvfs_ftrace` (R), `mtk_pm_domain_disable_unused`, `tcpci_late_sync` (R), `touch_boost`
- **Replaced** (5): `drm_display_helper` (R) → built-in DRM helpers, `drm_dma_helper` (R) → built-in DRM helpers, `dsi_panel_k7sr_38_0c_0b_video` (R) → panel-k7sr-38-0c-0b, `ft3418_i2c` → sea-touch, `xiaomi_touch` → sea-touch
- **Not needed** (6): `dsi_panel_k7sr_38_0c_0a_video` (R), `iommu_debug` (R), `iommu_test` (R), `mtk_smi_dbg` (R), `panel_tianma_nt36672e_vdo_120hz_vfp` (R), `panel_truly_ft8756_vdo` (R)
- **Not ported** (4): `iommu_secure` (R), `lct_tp`, `leds_mtk_pwm` (R), `pwm_mtk_disp` (R)

## GPU

Used by: Mali user space of the vendor.

- **Runs on the phone** (4): `ged`, `mtk_gpu_hal`, `mtk_gpufreq_mt6781`, `mtk_gpufreq_wrapper_legacy`
- **Replaced** (3): `mali_kbase_mt6781_r49` → mali_kbase (r54p1), `mali_mgm_mt6781_r49` → mali_mgm, `mali_prot_alloc_mt6781_r49` → mali_prot_alloc
- **Not needed** (2): *`met_gpu_adv_api`*, *`met_gpu_api`*
- **Not ported** (1): `mtk_gpu_qos`

## CPU speed, scheduler, performance

Used by: `power` HAL, `mtkpower`. The CPUs stay at the speed the boot loader sets until CPU_DVFS runs.

- **Builds for 6.18, not tried** (24): `CPU_DVFS`, `Upower`, `cdc_eem` (S), `dvfsrc_opp_mt6781` (R), `load_track`, `mediatek_eem`, `mediatek_static_power`, `mt6781_dcm` (R), `mtk_cm_mgr`, `mtk_cm_mgr_mt6781`, `mtk_cpuhp`, `mtk_dcm` (R), `mtk_dvfsrc` (R), `mtk_dvfsrc_devfreq`, `mtk_dvfsrc_helper`, `mtk_dvfsrc_regulator` (R), `mtk_dvfsrc_start`, `mtk_ioctl_powerhal`, `mtk_perf_common`, `mtk_ppm_v3`, `mtk_qos`, `powerhal_cpu_ctrl`, `sspm`, `uload_ind`
- **In the next test image** (4): `mtk_lpm_dbg_common_v1_legacy`, `mtk_lpm_dbg_mt6781_legacy`, `mtk_lpm_legacy`, `mtk_lpm_plat_v1_legacy`
- **Not needed** (3): *`cpumaxfreq`*, *`met_mcupm_api`*, *`met_sspm_api`*
- **Not ported** (11): `arm_dsu_pmu`, `cpufreq_sugov_ext`, `eas_ext`, `fpsgo`, `mtk_core_ctl`, `mtk_fpsgo`, `mtk_perf_ioctl`, `musb_boost`, `scheduler`, `task_turbo`, `teeperf` (R)

## Battery, charging, Type-C

Used by: `health` HAL, `fuelgauged`. Up to 18 W with the BQ25890, up to 33 W with the charge pump.

- **Builds for 6.18, not tried** (22): `adapter_class` (R), `charger_class` (R), `extcon_mtk_usb` (R), `extdev_io_class` (R), `mtk_battery_oc_throttling`, `mtk_bp_thl`, `mtk_charger_algorithm_class` (R), `mtk_charger_framework` (R), `mtk_chg_type_det` (R), `mtk_cpu_power_throttling`, `mtk_dynamic_loading_throttling`, `mtk_low_battery_throttling`, `mtk_md_power_throttling`, `mtk_pd_adapter` (R), `mtk_pd_charging` (R), `mtk_pep` (R), `mtk_pep20` (R), `mtk_pep40` (R), `pmic_lbat_service` (R), `pmic_lvsys_notify` (R), `rt_pd_manager` (R), `tcpc_class` (R)
- **Replaced** (3): `mt6358_battery` (R) → sea-battery, `mtk_battery_manager` (R) → sea-battery, `tcpc_rt1711h` (R) → tcpci_rt1711h (upstream)
- **Replaced** (1): `bq2597x_charger` (R) → sea-charge-pump
- **Not needed** (7): `bq2589x_charger` (R), `mt6370` (R), `mt6370_adc` (R), `mt6370_charger` (R), `mt6370_dbg` (R), `mt6370_regulator` (R), `pd_dbg_info` (R)
- **Not ported** (8): `ds28e16` (R), `mtk_charger_cooler`, `mtk_mdpm_v1`, `mtk_pbm`, `mtk_peak_power_budget`, `onewire_gpio` (R), `pd_policy_manager` (R), `xm_smart_chg` (R)

## Thermal

Used by: `thermal` HAL, `mi_thermald`, `thermalloadalgod`; protects the phone from heat.

- **Builds for 6.18, not tried** (1): `thermal_monitor`

## Fingerprint, vibrator, NFC, IR

Used by: `fingerprint` HAL (`/dev/goodix_fp`), vibrator service.

- **Replaced** (1): `aw8622_haptic` → sea-haptic
- **Not ported** (2): *`gf_fingerprint`*, `regulator_vibrator` (R)

## Security (TEE, GenieZone)

Used by: keymint, gatekeeper, soter (Microtrust TEE).

- **Runs on the phone** (2): `emi_mpu` (R), `isee` (R)
- **Builds for 6.18, not tried** (16): `cctrng` (S), `device_apc_common_legacy` (R), `device_apc_mt6781` (R), `devmpu` (R), `emi` (R), `emi_dummy` (R), `gz_ipc_mod`, `gz_irq_mod`, `gz_log_mod`, `gz_main_mod`, `gz_trusty_mod`, `gz_tz_system`, `gz_virtio_mod`, `macsec` (S), `mtk_emi` (R), `sec_rng` (R)
- **Replaced** (2): `mcDrvModule` (R) → isee, `sec` → isee
- **Not needed** (2): *`emi_mpu_test`*, *`met_emi_api`*
- **Loads in the test image, function not confirmed** (1): `rpmb_mtk` (R) → sea-rpmb, for reading only
- **Not ported** (2): `rpmb` (R), `tui_common`

## Storage and SD card

Used by: SD card (`mtk-mmc`), zram.

- **Runs on the phone** (1): `phy_mtk_ufs` (R)
- **Builds for 6.18, not tried** (4): `mtk_mmc` (R), `mtk_mmc_wp` (R), `zram` (S), `zsmalloc` (S)
- **Replaced** (1): `ufs_mediatek_mod` (R) → ufs-mediatek
- **Not needed** (4): `blocktag` (R), `mi_memory`, `mtk_mmc_dbg` (R), `ufs_mediatek_dbg` (R)

## USB

Used by: gadget functions and host mode.

- **Runs on the phone** (3): `musb_hdrc` (R), `phy_generic` (R), `phy_mtk_tphy` (R)
- **Builds for 6.18, not tried** (5): `cdc_ether` (S), `usb_meta` (R), `usbmon` (S), `usbnet` (S), `usbserial` (S)
- **Replaced** (1): `musb_main` (R) → musb_hdrc + mediatek
- **Not ported** (2): `mtk_u_ether`, `mtk_usb_f_rndis`

## Clocks, pins, PMIC, buses

Used by: loaded from the vendor ramdisk before Android starts.

- **Runs on the phone** (14): `8250_mtk` (R), `clk_mt6781` (R), `clk_mt6781_pg` (R), `i2c_mt65xx` (R), `mt6358_regulator` (R), `mt635x_auxadc` (R), `mt6397` (R), `mtk_kpd` (R), `mtk_pmic_keys` (R), `mtk_pmic_wrap` (R), `mtk_wdt` (R), `pinctrl_mt6781` (R), `reset_ti_syscon` (R), `rtc_mt6397` (R)
- **Loads in the test image, function not confirmed** (4): `mt6577_auxadc` (R), `reboot_mode`, `spi_mt65xx` (R), `syscon_reboot_mode`
- **Builds for 6.18, not tried** (5): `clkbuf` (R), `mtk_cqdma`, `mtk_dramc` (R), `mtk_socinfo` (R), `mtk_uart_apdma` (R)
- **Replaced** (5): `clk_common` (R) → in-tree clock code, `nvmem_mt635x_efuse` → mt635x-efuse, `nvmem_mtk_devinfo` (R) → mtk-devinfo, `pinctrl_mtk_v2` (R) → in-tree pinctrl code, `timer_mediatek` (R) → in-tree timer code
- **Not needed** (3): `clkdbg_mt6781` (R), `pinctrl_mtk_common_v2_debug` (R), `rt5133_regulator` (R)
- **Not ported** (7): `clk_chk_mt6781` (R), `clk_disable_unused`, `clk_fmeter_mt6781` (R), `fhctl`, `mtk_spi`, `mtk_spmi_pmic` (R), `spidev`

## Debug and statistics (not needed)

Used by: nothing in Android depends on them.

- **Builds for 6.18, not tried** (1): `trace_mmstat`
- **Not needed** (24): `aee_aed` (R), `aee_hangdet` (R), `aee_rs` (R), `binder_gki`, `bootprof` (R), `cache_parity` (R), `irq_dbg` (R), `log_store` (R), *`met`*, *`met_backlight_api`*, *`met_ipi_api`*, *`met_scmi_api`*, *`met_vcore_api`*, `miev` (R), `millet_binder`, `millet_core`, `millet_hs`, `millet_oem_cgroup`, `millet_pkg`, `millet_sig`, `monitor_hang` (R), `mrdump` (R), `mt63xx_debug`, `mtk_mmdebug_vcp_stub` (R)

## Other kernel modules

Used by: generic modules of the GKI kernel (USB network and serial adapters, CAN, PPP, virtio).

- **Builds for 6.18, not tried** (59): `6lowpan` (S), `8021q` (S), `9pnet` (S), `9pnet_fd` (S), `aqc111` (S), `asix` (S), `ax88179_178a` (S), `bsd_comp` (S), `btsdio` (S), `can` (S), `can_bcm` (S), `can_dev` (S), `can_gw` (S), `can_raw` (S), `cdc_acm` (S), `cdc_ncm` (S), `ftdi_sio` (S), `gzvm` (S), `ieee802154` (S), `ieee802154_6lowpan` (S), `ieee802154_socket` (S), `kheaders` (S), `l2tp_core` (S), `l2tp_ppp` (S), `libarc4` (S), `mac802154` (S), `memory_amms` (R), `mii` (S), `mme` (R), `nhc_dest` (S), `nhc_fragment` (S), `nhc_hop` (S), `nhc_ipv6` (S), `nhc_mobility` (S), `nhc_routing` (S), `nhc_udp` (S), `open_dice` (S), `ppp_deflate` (S), `ppp_generic` (S), `ppp_mppe` (S), `pppox` (S), `pps_core` (S), `pptp` (S), `ptp` (S), `r8152` (S), `r8153_ecm` (S), `rtl8150` (S), `slcan` (S), `slhc` (S), `tipc` (S), `vcan` (S), `vcpu_stall_detector` (S), `virtio_balloon` (S), `virtio_blk` (S), `virtio_console` (S), *`virtio_pci`* (S), `virtio_pci_modern_dev` (S), `vmw_vsock_virtio_transport` (S), `wwan` (S)
- **Not ported** (5): `cpu_id` (R), `diag` (S), *`ptp_kvm`* (S), `sha384_software` (R), `ucl_sha3` (R)
