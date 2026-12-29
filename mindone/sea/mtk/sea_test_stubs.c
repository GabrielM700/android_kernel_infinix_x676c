// SPDX-License-Identifier: GPL-2.0
/*
 * MT6781 (sea): stand-ins for functions of the DVFSRC, EMI and devapc modules
 * while those are not loaded. The test images use this; a full module set has
 * the real ones.
 */
#include <linux/module.h>
#include <linux/types.h>

/* voltages of scp_dvfs/dvfs-opp in the device tree, by DVFSRC level */
int mtk_dvfsrc_vcore_uv_table(u32 opp);
int mtk_dvfsrc_vcore_uv_table(u32 opp)
{
	static const int uv[] = { 800000, 700000, 650000, 600000 };

	return opp < ARRAY_SIZE(uv) ? uv[opp] : 0;
}
EXPORT_SYMBOL(mtk_dvfsrc_vcore_uv_table);

u32 dvfsrc_get_required_opp_peak_bw(void *np, int index);
u32 dvfsrc_get_required_opp_peak_bw(void *np, int index)
{
	return 0;
}
EXPORT_SYMBOL(dvfsrc_get_required_opp_peak_bw);

void mtk_emidbg_dump(void);
void mtk_emidbg_dump(void)
{
	pr_notice("sea: EMI status dump requested\n");
}
EXPORT_SYMBOL(mtk_emidbg_dump);

void register_devapc_vio_callback(void *cb);
void register_devapc_vio_callback(void *cb)
{
}
EXPORT_SYMBOL(register_devapc_vio_callback);

MODULE_DESCRIPTION("Stand-ins for DVFSRC, EMI and devapc on test images");
MODULE_LICENSE("GPL");
