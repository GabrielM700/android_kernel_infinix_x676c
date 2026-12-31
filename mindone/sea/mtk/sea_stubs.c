// SPDX-License-Identifier: GPL-2.0
/*
 * MT6781 (sea) bring-up: empty versions of optional MediaTek debug, profiling
 * and co-processor hooks, so that display and GPU load without those modules.
 */
#include <linux/clk.h>
#include <linux/clk-provider.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/notifier.h>
#include <linux/seq_file.h>
#include <linux/of.h>
#include <linux/of_clk.h>
#include <linux/platform_device.h>
#include <dt-bindings/clock/mt6781-clk.h>
#include <drm/drm_gem.h>
#include "clkchk.h"

/* clk-mt6781-pg only asks for the GPU mux */
struct provider_clk *get_all_provider_clks(bool is_internal)
{
	static struct provider_clk tbl[2];
	struct of_phandle_args pa = { .args_count = 1, .args[0] = TOP_MUX_MFG };
	struct clk *ck;

	if (tbl[0].ck)
		return tbl;
	pa.np = of_find_compatible_node(NULL, NULL, "mediatek,mt6781-topckgen");
	ck = pa.np ? of_clk_get_from_provider(&pa) : ERR_PTR(-ENODEV);
	of_node_put(pa.np);
	if (IS_ERR_OR_NULL(ck)) {
		pr_err("sea-stubs: no GPU mux: %ld\n", PTR_ERR(ck));
		return tbl;
	}
	tbl[0].ck_name = __clk_get_name(ck);
	tbl[0].ck = ck;
	return tbl;
}
EXPORT_SYMBOL_GPL(get_all_provider_clks);

/* ---- hooks that only return "nothing here" ---- */
#define STUB(ret, name, args, val)	\
	ret name args { return val; }	\
	EXPORT_SYMBOL_GPL(name)
#define STUB_VOID(name, args)		\
	void name args { }		\
	EXPORT_SYMBOL_GPL(name)

/* clock, SMI, IOMMU and interrupt dumps */
STUB_VOID(clkchk_external_dump, (void));
STUB(unsigned int, mt_get_fmeter_freq, (unsigned int id, int type), 0);
STUB_VOID(mt_irq_dump_status, (unsigned int irq));
STUB(s32, mtk_smi_dbg_hang_detect, (char *user), 0);
STUB_VOID(mtk_smi_dbg_dump_for_disp, (void));
STUB(int, mtk_smi_dbg_register_notifier, (struct notifier_block *nb), 0);
STUB(int, mtk_iommu_register_fault_callback,
     (int port, void *fn, void *cb_data, bool is_vpu), 0);

/* multimedia QoS and DVFS: the bootloader's operating point is kept */
STUB(int, mmdvfs_debug_status_dump, (struct seq_file *file), 0);
STUB(int, mmdvfs_stop_record, (void), 0);
STUB_VOID(mmqos_hrt_dump, (void));
STUB_VOID(mmqos_stop_record, (void));
STUB(int, mtk_set_mmmc_rg, (u32 a, u32 b, u32 c, u32 d, u32 e), 0);
STUB_VOID(mtk_emiisu_record_off, (void));
STUB(unsigned int, mtk_dramc_get_ddr_type, (void), 6 /* TYPE_LPDDR4X */);
void mml_pq_util_aee(const char *fmt, ...) { }
EXPORT_SYMBOL_GPL(mml_pq_util_aee);

/* no gate IC on an AMOLED panel */
STUB(int, _gate_ic_backlight_set, (unsigned int level), 0);
STUB(int, mtk_drm_gateic_set_backlight, (unsigned int level, char func), 0);

/* no DisplayPort on MT6781 */
STUB(ssize_t, drm_dp_dpcd_read, (void *aux, unsigned int offset, void *buf, size_t size), -ENODEV);
STUB(ssize_t, drm_dp_dpcd_write, (void *aux, unsigned int offset, void *buf, size_t size), -ENODEV);
STUB_VOID(drm_dp_link_train_clock_recovery_delay, (void *aux, const u8 *dpcd));
STUB_VOID(drm_dp_link_train_channel_eq_delay, (void *aux, const u8 *dpcd));
STUB(bool, drm_dp_clock_recovery_ok, (const u8 *status, int lanes), false);
STUB(bool, drm_dp_channel_eq_ok, (const u8 *status, int lanes), false);
STUB_VOID(drm_dp_aux_init, (void *aux));
STUB(int, drm_dp_aux_register, (void *aux), -ENODEV);
const struct vm_operations_struct drm_gem_dma_vm_ops = {
	.open = drm_gem_vm_open,
	.close = drm_gem_vm_close,
};
EXPORT_SYMBOL_GPL(drm_gem_dma_vm_ops);

/* no GPU co-processor (GPUEB) */
STUB_VOID(MTKGPUQoS_mode_ratio, (int mode));
/*
 * CONFIG_MALI_MTK_GPU_BM_2 is only on for its job layout (frame_nr), which the
 * vendor's Mali library uses; the bandwidth predictor behind it is left out.
 */
STUB_VOID(MTKGPUQoS_mode, (int seg_flag));
STUB_VOID(MTKGPUQoS_ddr_bw_term, (void));
STUB(u32, qos_get_frame_nr, (void), 0);
void (*ged_notify_gpu_fix_opp_fp)(int opp);
EXPORT_SYMBOL_GPL(ged_notify_gpu_fix_opp_fp);
void (*ged_notify_gpu_fix_freq_volt_fp)(unsigned int freq, unsigned int volt);
EXPORT_SYMBOL_GPL(ged_notify_gpu_fix_freq_volt_fp);
STUB(int, set_gpu_pre_throttle, (int temp, int index), 0);
STUB(int, set_gpu_pre_throttle_opp, (int opp, int index), 0);
STUB(void *, get_gpueb_ipidev, (void), NULL);
STUB(int, gpueb_get_send_PIN_ID_by_name, (char *name), -1);
STUB(int, gpueb_get_recv_PIN_ID_by_name, (char *name), -1);
STUB(int, gpueb_ipi_register, (void *dev, int id, void *cb, void *priv, void *msg), -ENODEV);
STUB(int, mtk_ipi_send_compl_to_gpueb, (int id, int opt, void *data, int len, unsigned long to), -ENODEV);

/*
 * Drivers that touch hardware another driver has to power or map first, without the device
 * tree saying so. A module's init has to wait until that one is there; being loaded after
 * it is not enough, as it may have to wait for others itself.
 */
static const struct {
	const char *module, *driver, *device;
} gate[] = {
	{ "mediatek_drm", "mtk-iommu", "14016000.iommu" },
	{ "ged", "gpufreq", "gpufreq" },
	{ "mali_kbase", "ged", "ged" },
	{ "snd_soc_mt6781_afe", "mt6358-sound", "mt6358-sound" },
	{ "mt6781_mt6366", "mt6781-audio", "11210000.mt6781-afe-pcm" },
};

static bool gate_open(int i)
{
	struct device_driver *drv = driver_find(gate[i].driver, &platform_bus_type);
	struct device *dev = drv ? driver_find_device_by_name(drv, gate[i].device) : NULL;
	bool bound = dev && device_is_bound(dev);

	put_device(dev);
	return bound;
}

static int gate_event(struct notifier_block *nb, unsigned long event, void *data)
{
	struct module *mod = data;
	int i, n;

	for (i = 0; event == MODULE_STATE_COMING && i < ARRAY_SIZE(gate); i++) {
		if (strcmp(mod->name, gate[i].module))
			continue;
		for (n = 0; n < 500 && !gate_open(i); n++)
			msleep(20);
		if (n == 500)
			pr_err("sea-stubs: %s starts without %s\n", gate[i].module, gate[i].driver);
		else if (n)
			pr_info("sea-stubs: %s waited %d ms for %s\n", gate[i].module, n * 20,
				gate[i].driver);
	}
	return NOTIFY_OK;
}

static struct notifier_block gate_nb = { .notifier_call = gate_event };

/*
 * The secure command queue, for protected video. Nothing here uses it, but the video
 * processor, the scaler and the face detector name it in the device tree, and the kernel
 * would hold them back until it gives up on a driver for it, half a minute into the boot.
 * The services that need them have given up by then.
 */
static int gce_sec_probe(struct platform_device *pdev)
{
	return 0;
}

static const struct of_device_id gce_sec_match[] = {
	{ .compatible = "mediatek,mailbox-gce-sec" },
	{ }
};

static struct platform_driver gce_sec_driver = {
	.probe = gce_sec_probe,
	.driver = {
		.name = "sea-gce-sec",
		.of_match_table = gce_sec_match,
		.suppress_bind_attrs = true,
	},
};

static int __init sea_stubs_init(void)
{
	int ret = register_module_notifier(&gate_nb);

	return ret ?: platform_driver_register(&gce_sec_driver);
}
module_init(sea_stubs_init);

MODULE_DESCRIPTION("MediaTek optional hooks, empty");
MODULE_LICENSE("GPL");
