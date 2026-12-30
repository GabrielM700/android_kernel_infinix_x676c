// SPDX-License-Identifier: GPL-2.0
/*
 * CPU frequency of the MT6781 (Redmi Note 12S): six Cortex-A55, two Cortex-A76
 * and the interconnect between them.
 *
 * Xiaomi's kernel leaves this to the firmware of the SSPM. Here the kernel sets
 * the PLLs and the PMIC itself, the way drivers/cpufreq/mediatek-cpufreq.c does
 * for the MT8186, which has the same CPUs, dividers and regulators. Frequencies,
 * voltages, post dividers, register offsets and the interconnect's table come
 * from cpufreq_v1/src/mach/mt6781 of the 4.19 release (table 6781T, the one the
 * stock kernel picks on this phone). The voltages are the signed-off ones, not
 * lowered per chip as the stock kernel does later (EEM).
 */
#include <linux/clk.h>
#include <linux/cpu.h>
#include <linux/cpufreq.h>
#include <linux/bitfield.h>
#include <linux/delay.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/platform_device.h>
#include <linux/pm_opp.h>
#include <linux/regulator/consumer.h>

#define NR_OPP		16

/* PLL control word */
#define PCW_CHG		BIT(31)
#define POSTDIV		GENMASK(26, 24)
#define PCW		GENMASK(21, 0)
#define PCW_SHIFT	14
#define PLL_IN_MHZ	26

/* CPU_PLLDIV_CFG: divider in 21:17, source in 10:9 */
#define CK_DIV		GENMASK(21, 17)
#define CK_DIV1		8
#define CK_DIV2		10
#define CK_SRC		GENMASK(10, 9)
#define SRC_ARMPLL	1
#define SRC_MAINPLL	2	/* 1092 MHz */

/*
 * While a PLL changes its cluster runs from the main PLL divided by two, 546 MHz.
 * Every block is good for that from this voltage on, so it is also the lowest one.
 */
#define VPROC_MIN	675000
#define VPROC_MAX	1118750
#define VSRAM_MIN	850000
#define VSRAM_MAX	1118750
#define VSRAM_DIFF_MIN	100000
#define VSRAM_DIFF_MAX	250000

enum { LL, L, CCI, NR_BLOCK };
enum { RAIL_LL_CCI, RAIL_L, NR_RAIL };

struct sea_opp {
	u16 mhz;
	u32 uv;
};

static const struct sea_opp opps[NR_BLOCK][NR_OPP] = {
	[LL] = {
		{ 2000, 1031250 }, { 1933, 1006250 }, { 1866, 981250 }, { 1800, 950000 },
		{ 1733, 925000 }, { 1666, 900000 }, { 1618, 875000 }, { 1500, 856250 },
		{ 1375, 825000 }, { 1275, 800000 }, { 1175, 775000 }, { 1075, 750000 },
		{ 975, 725000 }, { 875, 700000 }, { 774, 675000 }, { 500, 675000 },
	},
	[L] = {
		{ 2050, 1118750 }, { 1986, 1093750 }, { 1923, 1062500 }, { 1860, 1037500 },
		{ 1796, 1012500 }, { 1733, 981250 }, { 1670, 956250 }, { 1530, 912500 },
		{ 1419, 875000 }, { 1308, 843750 }, { 1169, 800000 }, { 1085, 775000 },
		{ 1002, 743750 }, { 919, 718750 }, { 835, 693750 }, { 774, 675000 },
	},
	[CCI] = {
		{ 1400, 1031250 }, { 1330, 993750 }, { 1260, 950000 }, { 1190, 906250 },
		{ 1155, 887500 }, { 1120, 862500 }, { 1050, 843750 }, { 980, 818750 },
		{ 927, 800000 }, { 875, 781250 }, { 822, 768750 }, { 752, 743750 },
		{ 682, 718750 }, { 612, 693750 }, { 560, 675000 }, { 500, 675000 },
	},
};

/* the interconnect follows the faster of what each cluster asks for */
static const u8 cci_for[2][NR_OPP] = {
	[LL] = { 7, 7, 8, 9, 9, 10, 10, 11, 12, 13, 13, 14, 15, 15, 15, 15 },
	[L] = { 6, 7, 7, 8, 9, 9, 10, 11, 12, 12, 14, 14, 15, 15, 15, 15 },
};

static const struct {
	const char *name;
	u32 pll, div;
	int rail;
} blocks[NR_BLOCK] = {
	[LL] = { "A55", 0x204, 0xa2a0, RAIL_LL_CCI },
	[L] = { "A76", 0x214, 0xa2a4, RAIL_L },
	[CCI] = { "interconnect", 0x2a4, 0xa2e0, RAIL_LL_CCI },
};

static struct {
	struct device *dev;
	struct mutex lock;
	void __iomem *apmixed, *mcucfg;
	struct regulator *proc[NR_RAIL], *sram[NR_RAIL];
	int uv[NR_RAIL];
	int idx[NR_BLOCK];
	bool broken;
	struct cpufreq_frequency_table table[2][NR_OPP + 1];
} sea = { .lock = __MUTEX_INITIALIZER(sea.lock) };

static unsigned int sea_read_khz(int b)
{
	u32 con = readl(sea.apmixed + blocks[b].pll);
	u32 div = readl(sea.mcucfg + blocks[b].div);
	unsigned int khz;

	if (FIELD_GET(CK_SRC, div) == SRC_MAINPLL)
		khz = 1092000;
	else if (FIELD_GET(CK_SRC, div) != SRC_ARMPLL)
		return PLL_IN_MHZ * 1000;
	else
		khz = (FIELD_GET(PCW, con) * PLL_IN_MHZ * 1000ULL >> PCW_SHIFT) >>
		      FIELD_GET(POSTDIV, con);
	switch (FIELD_GET(CK_DIV, div)) {
	case CK_DIV2:
		return khz / 2;
	case 11:
		return khz / 4;
	default:
		return khz;
	}
}

static void sea_div(int b, u32 mask, u32 val)
{
	void __iomem *reg = sea.mcucfg + blocks[b].div;

	writel((readl(reg) & ~mask) | val, reg);
	readl(reg);
	udelay(1);
}

static void sea_set_pll(int b, unsigned int mhz)
{
	void __iomem *reg = sea.apmixed + blocks[b].pll;
	unsigned int post = mhz >= 1670 ? 0 : mhz >= 800 ? 1 : 2;
	u32 val = readl(reg) & ~(POSTDIV | PCW);

	sea_div(b, CK_DIV, FIELD_PREP(CK_DIV, CK_DIV2));
	sea_div(b, CK_SRC, FIELD_PREP(CK_SRC, SRC_MAINPLL));
	val |= FIELD_PREP(POSTDIV, post) |
	       FIELD_PREP(PCW, ((mhz << post) << PCW_SHIFT) / PLL_IN_MHZ);
	writel(val | PCW_CHG, reg);
	readl(reg);
	udelay(30);
	sea_div(b, CK_SRC, FIELD_PREP(CK_SRC, SRC_ARMPLL));
	sea_div(b, CK_DIV, FIELD_PREP(CK_DIV, CK_DIV1));
}

static int sea_reg_set(struct regulator *reg, int uv, int max, int step)
{
	int ret = regulator_set_voltage(reg, uv, max);

	/* the PMIC ramps at 12.5 mV/us up and 5 mV/us down */
	udelay(10 + step / (step > 0 ? 12500 : -5000));
	return ret;
}

/* move one rail, its SRAM supply 100 to 250 mV above it on the way */
static int sea_set_rail(int r, int target)
{
	int vsram = regulator_get_voltage(sea.sram[r]);
	int v = sea.uv[r], next, sram, ret;

	if (vsram < 0)
		return vsram;
	while (v != target) {
		if (target > v) {
			sram = clamp(min(target + VSRAM_DIFF_MIN, v + VSRAM_DIFF_MAX),
				     VSRAM_MIN, VSRAM_MAX);
			if (sram > vsram) {
				ret = sea_reg_set(sea.sram[r], sram, VSRAM_MAX + 6250, sram - vsram);
				if (ret)
					return ret;
				vsram = sram;
			}
			next = vsram >= VSRAM_MAX ? target : min(target, vsram - VSRAM_DIFF_MIN);
			ret = sea_reg_set(sea.proc[r], next, VPROC_MAX + 6250, next - v);
			if (ret)
				return ret;
		} else {
			next = max(target, vsram - VSRAM_DIFF_MAX);
			ret = sea_reg_set(sea.proc[r], next, VPROC_MAX + 6250, next - v);
			if (ret)
				return ret;
			sram = clamp(next + VSRAM_DIFF_MIN, VSRAM_MIN, VSRAM_MAX);
			if (sram < vsram) {
				ret = sea_reg_set(sea.sram[r], sram, VSRAM_MAX + 6250, sram - vsram);
				if (ret)
					return ret;
				vsram = sram;
			}
		}
		v = next;
		sea.uv[r] = v;
	}
	return 0;
}

static int sea_rail_need(int r, const int *idx)
{
	int b, uv = VPROC_MIN;

	for (b = 0; b < NR_BLOCK; b++)
		if (blocks[b].rail == r)
			uv = max_t(int, uv, opps[b][idx[b]].uv);
	return uv;
}

static int sea_apply(int b, int i)
{
	int idx[NR_BLOCK], r, k, ret;

	memcpy(idx, sea.idx, sizeof(idx));
	idx[b] = i;
	idx[CCI] = min(cci_for[LL][idx[LL]], cci_for[L][idx[L]]);

	/* voltages up first; the old ones still have to hold until the clocks are down */
	for (r = 0; r < NR_RAIL; r++) {
		k = max(sea_rail_need(r, idx), sea_rail_need(r, sea.idx));
		if (k > sea.uv[r]) {
			ret = sea_set_rail(r, k);
			if (ret)
				return ret;
		}
	}
	for (k = 0; k < NR_BLOCK; k++) {
		if (idx[k] == sea.idx[k])
			continue;
		sea_set_pll(k, opps[k][idx[k]].mhz);
		sea.idx[k] = idx[k];
	}
	for (r = 0; r < NR_RAIL; r++) {
		k = sea_rail_need(r, sea.idx);
		if (k < sea.uv[r]) {
			ret = sea_set_rail(r, k);
			if (ret)
				return ret;
		}
	}
	return 0;
}

static int sea_block(unsigned int cpu)
{
	return cpu < 6 ? LL : L;
}

static int sea_target_index(struct cpufreq_policy *policy, unsigned int index)
{
	int ret;

	mutex_lock(&sea.lock);
	ret = sea.broken ? -EIO : sea_apply(sea_block(policy->cpu), index);
	if (ret && !sea.broken) {
		/* the clocks stay where they are, with the voltage they had or more */
		sea.broken = true;
		dev_err(sea.dev, "voltage change failed (%d), frequencies stay\n", ret);
	}
	mutex_unlock(&sea.lock);
	return ret;
}

static unsigned int sea_get(unsigned int cpu)
{
	return sea_read_khz(sea_block(cpu));
}

static int sea_init(struct cpufreq_policy *policy)
{
	int b = sea_block(policy->cpu), cpu;
	struct device *dev = get_cpu_device(policy->cpu);

	for_each_possible_cpu(cpu)
		if (sea_block(cpu) == b)
			cpumask_set_cpu(cpu, policy->cpus);
	policy->freq_table = sea.table[b];
	policy->cpuinfo.transition_latency = 500 * NSEC_PER_USEC;
	policy->cur = opps[b][sea.idx[b]].mhz * 1000;
	/* only for the energy model; the tables here decide */
	if (dev && dev_pm_opp_of_add_table(dev))
		dev_info(sea.dev, "no operating points for the energy model\n");
	return 0;
}

static void sea_register_em(struct cpufreq_policy *policy)
{
	struct device *dev = get_cpu_device(policy->cpu);

	if (dev && dev_pm_opp_get_opp_count(dev) > 0)
		dev_pm_opp_of_register_em(dev, policy->related_cpus);
}

static struct cpufreq_driver sea_cpufreq = {
	.name = "sea-cpufreq",
	.flags = CPUFREQ_HAVE_GOVERNOR_PER_POLICY | CPUFREQ_IS_COOLING_DEV,
	.init = sea_init,
	.verify = cpufreq_generic_frequency_table_verify,
	.target_index = sea_target_index,
	.get = sea_get,
	.register_em = sea_register_em,
};

static int sea_cpufreq_probe(struct platform_device *pdev)
{
	static const char * const proc[] = { "proc2", "proc1" }, * const sram[] = { "sram_proc2", "sram_proc1" };
	struct device *dev = &pdev->dev;
	struct device_node *np;
	struct clk *mainpll;
	int b, r, i, khz, start[NR_BLOCK], ret;

	sea.dev = dev;
	for (r = 0; r < NR_RAIL; r++) {
		sea.proc[r] = devm_regulator_get_exclusive(dev, proc[r]);
		if (IS_ERR(sea.proc[r]))
			return dev_err_probe(dev, PTR_ERR(sea.proc[r]), "%s\n", proc[r]);
		sea.sram[r] = devm_regulator_get_exclusive(dev, sram[r]);
		if (IS_ERR(sea.sram[r]))
			return dev_err_probe(dev, PTR_ERR(sea.sram[r]), "%s\n", sram[r]);
		sea.uv[r] = regulator_get_voltage(sea.proc[r]);
		dev_info(dev, "%s %d uV, %s %d uV\n", proc[r], sea.uv[r], sram[r],
			 regulator_get_voltage(sea.sram[r]));
		if (sea.uv[r] < 500000 || sea.uv[r] > VPROC_MAX + 6250)
			return dev_err_probe(dev, -EINVAL, "unexpected voltage\n");
	}
	mainpll = devm_clk_get_enabled(dev, "mainpll");
	if (IS_ERR(mainpll))
		return dev_err_probe(dev, PTR_ERR(mainpll), "mainpll\n");
	if (clk_get_rate(mainpll) / 1000000 != 1092)
		return dev_err_probe(dev, -EINVAL, "main PLL at %lu Hz\n", clk_get_rate(mainpll));

	np = of_find_compatible_node(NULL, NULL, "mediatek,mt6781-apmixed");
	sea.apmixed = of_iomap(np, 0);
	of_node_put(np);
	np = of_find_compatible_node(NULL, NULL, "mediatek,mcucfg");
	sea.mcucfg = of_iomap(np, 0);
	of_node_put(np);
	if (!sea.apmixed || !sea.mcucfg)
		return -ENOMEM;

	for (b = 0; b < NR_BLOCK; b++) {
		khz = sea_read_khz(b);
		/* the next table entry that is not slower */
		for (i = NR_OPP - 1; i > 0 && opps[b][i].mhz * 1000 < khz - 1000; i--)
			;
		start[b] = i;
		dev_info(dev, "%s: %d kHz (pll %#x, div %#x), entry %d\n", blocks[b].name, khz,
			 readl(sea.apmixed + blocks[b].pll), readl(sea.mcucfg + blocks[b].div), i);
	}

	/*
	 * Bring everything onto the table: first the voltage the current clocks need
	 * at most, then the clocks.
	 */
	mutex_lock(&sea.lock);
	memcpy(sea.idx, start, sizeof(start));
	ret = 0;
	for (r = 0; r < NR_RAIL && !ret; r++)
		if (sea_rail_need(r, sea.idx) > sea.uv[r])
			ret = sea_set_rail(r, sea_rail_need(r, sea.idx));
	for (b = 0; b < NR_BLOCK && !ret; b++)
		sea_set_pll(b, opps[b][sea.idx[b]].mhz);
	if (!ret)
		ret = sea_apply(LL, sea.idx[LL]);
	mutex_unlock(&sea.lock);
	if (ret)
		return dev_err_probe(dev, ret, "first voltage change\n");

	for (b = 0; b < 2; b++) {
		for (i = 0; i < NR_OPP; i++) {
			sea.table[b][i].driver_data = i;
			sea.table[b][i].frequency = opps[b][i].mhz * 1000;
		}
		sea.table[b][i].frequency = CPUFREQ_TABLE_END;
	}
	ret = cpufreq_register_driver(&sea_cpufreq);
	dev_info(dev, "A55 %u, A76 %u, interconnect %u kHz: %d\n", sea_read_khz(LL),
		 sea_read_khz(L), sea_read_khz(CCI), ret);
	return ret;
}

static const struct of_device_id sea_cpufreq_of_match[] = {
	{ .compatible = "mediatek,mt-cpufreq" },
	{ }
};
MODULE_DEVICE_TABLE(of, sea_cpufreq_of_match);

static struct platform_driver sea_cpufreq_driver = {
	.driver = {
		.name = "sea-cpufreq",
		.of_match_table = sea_cpufreq_of_match,
		.suppress_bind_attrs = true,
	},
	.probe = sea_cpufreq_probe,
};
builtin_platform_driver(sea_cpufreq_driver);

MODULE_DESCRIPTION("CPU and interconnect frequency of the MT6781");
MODULE_LICENSE("GPL");
