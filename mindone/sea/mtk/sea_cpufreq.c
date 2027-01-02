// SPDX-License-Identifier: GPL-2.0
/*
 * CPU frequency of the MT6781 (Redmi Note 12S): six Cortex-A55, two Cortex-A76
 * and the interconnect between them.
 *
 * As in Xiaomi's kernels, 4.19 and 6.6 alike, the firmware of the SSPM changes the
 * PLLs and the voltages. The kernel hands it a table in shared memory, tells it
 * which clusters run and writes the wanted table entry; the firmware picks the
 * frequency of the interconnect. Setting the PLLs from here, the way
 * drivers/cpufreq/mediatek-cpufreq.c does for the MT8186, stops this phone.
 *
 * Layout of the shared memory, commands and tables: cpufreq_v1 of the 4.19 release,
 * mach/mt6781 (table 6781T, the one the stock kernel picks on this phone).
 *
 * a76_max_khz lowers the limit of the A76. /sys/devices/system/cpu/cpufreq/policy6/real_clock
 * tells what the firmware and the PLL report and what comes of it, by counting cycles.
 */
#include <linux/bitfield.h>
#include <linux/cpu.h>
#include <linux/cpufreq.h>
#include <linux/delay.h>
#include <linux/io.h>
#include <linux/irq_work.h>
#include <linux/kthread.h>
#include <linux/module.h>
#include <linux/notifier.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/panic_notifier.h>
#include <linux/platform_device.h>
#include <linux/pm_opp.h>
#include <linux/pm_qos.h>
#include <linux/proc_fs.h>
#include <linux/regulator/consumer.h>
#include <linux/smp.h>
#include <linux/soc/mediatek/mtk_tinysys_ipi.h>
#include <linux/workqueue.h>

#include "sea_battery.h"

/* the SSPM driver: its device and the channel for CPU frequencies */
extern struct mtk_ipi_device sspm_ipidev;
extern unsigned int is_sspm_ready(void);
#define CH_CMD			5
#define CH_REPORT		14

#define NR_OPP			16

/* shared memory */
#define OFFS_GUARD		0x0000
#define GUARD0			0x55aa55aa
#define GUARD1			0xaa55aa55
#define OFFS_TABLE(c)		(0x0010 + (c) * 36 * 4)
#define OFFS_TABLE_END		0x0250
#define OFFS_DATA		0x02a0
#define OFFS_SCHED_OFF		0x02bc	/* the scheduler sets no entry of its own */
#define OFFS_NEW_VOLT(c)	(0x0300 + (c) * 4)	/* the voltages of a cluster changed */
#define OFFS_LIMIT(c)		(0x0320 + (c) * 4)
#define OFFS_CUR(c)		(0x0354 + (c) * 4)
#define OFFS_WANT(c)		(0x037c + (c) * 4)
#define OFFS_CCI_CHANGE		0x0f98
#define OFFS_CCI_MODE		0x0f9c
#define OFFS_CCI_MAP		0x0fa0
#define OFFS_IMAX_MAP		0x11a0
#define OFFS_IMAX_EN		0x11c4	/* 0 off, 1 on, 2 MPMM of the cores */
#define OFFS_IMAX_CHANGE	0x11c8
#define OFFS_IMAX_THERMAL_EN	0x11d4
#define CSRAM_SIZE		0x1400

enum { CMD_INIT_TABLE, CMD_INIT, CMD_CLUSTER };

struct sea_cmd {
	u32 cmd, arg[3];
};

/* only read here, to show what the firmware did */
#define PLL_POSTDIV		GENMASK(26, 24)
#define PLL_PCW			GENMASK(21, 0)
#define CLK_DIV			GENMASK(21, 17)	/* 8 none, 10 by two, 11 by four */

enum { LL, L, CCI, NR_BLOCK };

struct sea_opp {
	u16 mhz;
	u8 volt;	/* 500 mV + 6.25 mV steps, as signed off */
	u8 post;	/* PLL post divider: 1, 2 or 4 */
	u8 div;		/* and the divider behind it, 1 when left out */
};

/*
 * The last entry of each table is not MediaTek's, it is for a phone that has next to nothing to
 * do: their tables end at 500, 774 and 500 MHz. The firmware has no room for more than 16, so a
 * step in the middle went for it, 875, 919 and 1155 MHz. 500 MHz at 600 mV is what they give the
 * A55 and the interconnect, which need the same as the A76 at 774. The other two continue that
 * slope, 0.27 mV per MHz, by less than it allows: 300 MHz would come to 545 mV. But what a
 * voltage that low breaks is not only speed, so no further without trying, see low_mv.
 * The PLLs do not run below 1500 MHz, hence two dividers for 300.
 */
#define LOW		(NR_OPP - 1)
#define LOW_VOLT	12	/* 575 mV */

static const struct sea_opp opps[NR_BLOCK][NR_OPP] = {
	[LL] = {
		{ 2000, 85, 1 }, { 1933, 81, 1 }, { 1866, 77, 1 }, { 1800, 72, 1 },
		{ 1733, 68, 1 }, { 1666, 64, 2 }, { 1618, 60, 2 }, { 1500, 57, 2 },
		{ 1375, 52, 2 }, { 1275, 48, 2 }, { 1175, 44, 2 }, { 1075, 40, 2 },
		{ 975, 36, 2 }, { 774, 28, 4 }, { 500, 16, 4 }, { 300, LOW_VOLT, 4, 2 },
	},
	/*
	 * Nothing above 2060 MHz, MediaTek has 2050. The chip has a limit for the PLLs: what comes
	 * to more than about 2066 MHz here is not taken, or only without its divider. Asked for
	 * 2400 MHz the firmware says 2400, and the cores run at 600, counted. The SSPM firmware
	 * also cuts at 1120 mV, which 2050 MHz already has.
	 */
	[L] = {
		{ 2060, 99, 1 }, { 1986, 95, 1 }, { 1923, 90, 1 }, { 1860, 86, 1 },
		{ 1796, 82, 1 }, { 1733, 77, 1 }, { 1670, 73, 1 }, { 1530, 66, 2 },
		{ 1419, 60, 2 }, { 1308, 55, 2 }, { 1169, 48, 2 }, { 1085, 44, 2 },
		{ 1002, 39, 2 }, { 835, 31, 2 }, { 774, 28, 4 }, { 500, 16, 4 },
	},
	[CCI] = {
		{ 1400, 85, 2 }, { 1330, 79, 2 }, { 1260, 72, 2 }, { 1190, 65, 2 },
		{ 1120, 58, 2 }, { 1050, 55, 2 }, { 980, 51, 2 }, { 927, 48, 2 },
		{ 875, 45, 2 }, { 822, 43, 2 }, { 752, 39, 2 }, { 682, 35, 4 },
		{ 612, 31, 4 }, { 560, 28, 4 }, { 500, 16, 4 }, { 400, LOW_VOLT, 4 },
	},
};

/*
 * The interconnect follows the faster of what each cluster asks for. The firmware
 * takes one map for normal use and one for performance mode, which stays off.
 *
 * cci_mode: 0 that map, 1 the one for performance: the way to the L3 and to memory runs at
 * 1400 MHz instead of 1050 while a big core runs at its fastest. Both are MediaTek's, and
 * games switch to the second one in the stock kernels. cci_min and cci_max narrow either.
 */
static int cci_mode;
static int cci_min = 400, cci_max = 1400;	/* MHz */

/*
 * mV added to every entry of a table, in steps of 6.25, the way the stock kernels' voltage
 * calibration (EEM) hands the firmware another table while it runs. The table is the one
 * MediaTek signed off for the worst chip; most do with less. More than 1118 mV the firmware
 * never gives, and less than 600 mV is in none of the tables.
 */
static int volt_offset[NR_BLOCK];
#define VOLT_LOWEST	16
#define VOLT_HIGHEST	99

/*
 * low_steps: 1 to use the last entries. 0 at first, and then the firmware does not see them: the
 * one before is there twice, so the phone starts with nothing but what MediaTek signed off. The
 * firmware reads the table in the shared memory at every change, so an entry can be swapped while
 * nobody uses it. The module sea_oc_turbo turns them on and watches for crashes.
 * low_mv: the voltage of the A55 and the interconnect at theirs. Both are on one rail, which
 * gets what the higher one of the two asks for, so it only goes down with both down there.
 */
static int low_steps;
static int low_mv = 600;

/*
 * 300 MHz is the only entry with the second divider, which is in a register of the CPU complex.
 * If the sleep of that lost it, the A55 would wake up at 600 MHz with the voltage for 300. So
 * look whenever it leaves that entry, and take the entry away for good the first time.
 */
static unsigned int low_kept, low_lost;

static const u8 cci_for[2][2][NR_OPP] = {
	{
		[LL] = { 6, 6, 7, 8, 8, 9, 9, 10, 11, 12, 12, 13, 14, 14, 14, 15 },
		[L] = { 5, 6, 6, 7, 8, 8, 9, 10, 11, 11, 13, 13, 14, 14, 14, 15 },
	}, {
		[LL] = { 0, 1, 1, 2, 3, 3, 4, 5, 11, 12, 12, 13, 14, 14, 14, 15 },
		[L] = { 0, 0, 1, 1, 2, 3, 3, 5, 11, 11, 13, 13, 14, 14, 14, 15 },
	},
};

static const u8 imax_map[2][17] = {
	{ 5, 22, 23, 25, 26, 28, 30 },
	{ 5, 22, 23, 25, 26, 28, 30 },
};

static const struct {
	const char *name;
	u32 pll, div;
} blocks[NR_BLOCK] = {
	[LL] = { "A55", 0x204, 0xa2a0 },
	[L] = { "A76", 0x214, 0xa2a4 },
	[CCI] = { "interconnect", 0x2a4, 0xa2e0 },
};

static struct {
	struct device *dev;
	void __iomem *csram, *apmixed, *mcucfg;
	struct regulator *supply[4];
	struct cpufreq_frequency_table table[2][NR_OPP + 1];
	int ack;
	u32 report[4];
	bool running[2];
	bool ready;
	struct freq_qos_request a76_max;
	struct freq_qos_request weak_max[2];
} sea;

static DEFINE_MUTEX(sea_param_lock);
static unsigned int a76_max_khz = 2060000;
static int imax = -1;

static const char * const supplies[] = { "proc2", "sram_proc2", "proc1", "sram_proc1" };

/* the frequency in MHz that comes out of a PLL and the divider behind it */
static unsigned int sea_pll(int b)
{
	u32 con = readl(sea.apmixed + blocks[b].pll);
	u32 div = FIELD_GET(CLK_DIV, readl(sea.mcucfg + blocks[b].div));

	return (FIELD_GET(PLL_PCW, con) * 26ULL >> 14) >>
	       (FIELD_GET(PLL_POSTDIV, con) + (div == 11 ? 2 : div == 10));
}

/* what the hardware is set to, whoever did it */
static void sea_show(const char *when)
{
	int uv[4], b, i;

	for (i = 0; i < 4; i++)
		uv[i] = IS_ERR_OR_NULL(sea.supply[i]) ? 0 :
			regulator_get_voltage(sea.supply[i]) / 1000;
	dev_info(sea.dev, "%s: A55 and interconnect %d/%d mV, A76 %d/%d mV\n", when,
		 uv[0], uv[1], uv[2], uv[3]);
	for (b = 0; b < NR_BLOCK; b++)
		dev_info(sea.dev, "%s: %s %u MHz (pll %#x, div %#x), entry %u\n", when,
			 blocks[b].name, sea_pll(b), readl(sea.apmixed + blocks[b].pll),
			 readl(sea.mcucfg + blocks[b].div), readl(sea.csram + OFFS_CUR(b)));
}

#define ADDS	128UL
#define ROUNDS	4000UL

/* a chain of additions takes the A55 and the A76 one cycle each */
static void sea_count(void *mhz)
{
	unsigned long x = 0, n = ROUNDS;
	u64 t = ktime_get_ns();

	asm volatile("1:\n"
		     ".rept 128\n"
		     "add %0, %0, #1\n"
		     ".endr\n"
		     "subs %1, %1, #1\n"
		     "b.ne 1b\n" : "+r" (x), "+r" (n) : : "cc");
	t = ktime_get_ns() - t;
	*(unsigned int *)mhz = div64_u64(ADDS * ROUNDS * 1000, t);
}

static int sea_send(u32 cmd, u32 arg0, u32 arg1)
{
	struct sea_cmd msg = { .cmd = cmd, .arg = { arg0, arg1 } };
	int ret;

	ret = mtk_ipi_send_compl(&sspm_ipidev, CH_CMD, IPI_SEND_POLLING, &msg,
				 sizeof(msg) / 4, 2000);
	if (ret)
		dev_err(sea.dev, "the SSPM did not answer command %u (%u, %u): %d\n",
			cmd, arg0, arg1, ret);
	return ret ? -EIO : 0;
}

/* The firmware reports where it logs. Nobody reads that, but the queue has to drain. */
static int sea_reports(void *unused)
{
	while (!kthread_should_stop())
		if (mtk_ipi_recv(&sspm_ipidev, CH_REPORT))
			msleep(1000);
	return 0;
}

/* kHz by the state of the battery, see sea_battery.h */
static const s32 weak_khz[][2] = {
	[SEA_BATTERY_STRONG] = { FREQ_QOS_MAX_DEFAULT_VALUE, FREQ_QOS_MAX_DEFAULT_VALUE },
	[SEA_BATTERY_NO_OC] = { FREQ_QOS_MAX_DEFAULT_VALUE, FREQ_QOS_MAX_DEFAULT_VALUE },
	[SEA_BATTERY_WEAK] = { 1800000, 1670000 },
	[SEA_BATTERY_VERY_WEAK] = { 1275000, 1085000 },
};

/* the GPU has its own limits for these, in gpu-oc.patch */
extern void sea_gpufreq_weak(unsigned int level);

static DEFINE_MUTEX(weak_lock);		/* weak_level and weak_max */
static unsigned int weak_level;

static int sea_weak(struct notifier_block *nb, unsigned long level, void *unused)
{
	int b;

	if (level >= ARRAY_SIZE(weak_khz))
		return NOTIFY_DONE;
	sea_gpufreq_weak(level);
	guard(mutex)(&weak_lock);
	weak_level = level;
	for (b = LL; b <= L; b++)
		if (freq_qos_request_active(&sea.weak_max[b]))
			freq_qos_update_request(&sea.weak_max[b], weak_khz[level][b]);
	return NOTIFY_OK;
}

static struct notifier_block sea_weak_nb = { .notifier_call = sea_weak };

/* what the firmware is to see at an entry */
static const struct sea_opp *sea_opp(int b, int i)
{
	return &opps[b][i == LOW && !low_steps ? LOW - 1 : i];
}

static u32 sea_volt(int b, int i)
{
	int volt = sea_opp(b, i)->volt, lowest = VOLT_LOWEST;

	if (volt < VOLT_LOWEST)
		volt = lowest = DIV_ROUND_UP((low_mv - 500) * 100, 625);
	return clamp(volt + DIV_ROUND_CLOSEST(volt_offset[b] * 100, 625), lowest, VOLT_HIGHEST);
}

static void sea_new_volt(int b)
{
	int i;

	for (i = 0; i < NR_OPP; i++)
		writel(sea_volt(b, i) << 16 | sea_opp(b, i)->mhz,
		       sea.csram + OFFS_TABLE(b) + i * 4);
	mb();	/* the whole table before the flag */
	writel(1, sea.csram + OFFS_NEW_VOLT(b));
}

static u32 sea_divs(int b, int i)
{
	return max(sea_opp(b, i)->div, 1) << 16 | sea_opp(b, i)->post;
}

/* nobody is at the last entries now. Either order of the two words is a valid clock */
static void sea_swap_low(void)
{
	int b;

	for (b = 0; b < NR_BLOCK; b++) {
		writel(sea_divs(b, LOW), sea.csram + OFFS_TABLE(b) + (NR_OPP + LOW) * 4);
		sea_new_volt(b);
	}
}

/* both maps, for every pair of entries of the two clusters */
static void sea_cci_map(void)
{
	int low = low_steps ? LOW : LOW - 1, high = 0, i, j, m;

	while (low > 0 && opps[CCI][low].mhz < cci_min)
		low--;
	while (high < low && opps[CCI][high].mhz > cci_max)
		high++;
	for (m = 0; m < 2; m++)
		for (i = 0; i < NR_OPP; i++)
			for (j = 0; j < NR_OPP; j++)
				writeb(clamp_t(int, min(cci_for[m][LL][i], cci_for[m][L][j]),
					       high, low),
				       sea.csram + OFFS_CCI_MAP + (m * NR_OPP + i) * NR_OPP + j);
}

static void sea_new_cci(void)
{
	sea_cci_map();
	writel(cci_mode, sea.csram + OFFS_CCI_MODE);
	mb();	/* map and mode before the flag */
	writel(1, sea.csram + OFFS_CCI_CHANGE);
}

static void sea_fill_tables(u32 mode)
{
	int b, i;

	writel(GUARD0, sea.csram + OFFS_GUARD);
	writel(GUARD1, sea.csram + OFFS_GUARD + 4);
	writel(GUARD0, sea.csram + OFFS_GUARD + 8);
	writel(GUARD1, sea.csram + OFFS_GUARD + 12);
	memset_io(sea.csram + OFFS_DATA, 0, CSRAM_SIZE - OFFS_DATA);
	writel(GUARD0, sea.csram + OFFS_DATA);
	for (b = LL; b <= L; b++)
		writel(NR_OPP - 1, sea.csram + OFFS_LIMIT(b));	/* fastest 0, slowest 15 */

	memset_io(sea.csram + OFFS_TABLE(0), 0, OFFS_TABLE_END - OFFS_TABLE(0));
	for (b = 0; b < NR_BLOCK; b++) {
		void __iomem *tab = sea.csram + OFFS_TABLE(b);

		for (i = 0; i < NR_OPP; i++) {
			writel(sea_volt(b, i) << 16 | sea_opp(b, i)->mhz, tab + i * 4);
			writel(sea_divs(b, i), tab + (NR_OPP + i) * 4);
		}
		writel(~0, tab + 2 * NR_OPP * 4);
	}
	writel(~0, sea.csram + OFFS_TABLE(3) + 2 * NR_OPP * 4);

	sea_cci_map();
	for (i = 0; i < sizeof(imax_map); i++)
		writeb(imax_map[i / 17][i % 17], sea.csram + OFFS_IMAX_MAP + i);
	writel(mode, sea.csram + OFFS_IMAX_EN);
	writel(1, sea.csram + OFFS_IMAX_THERMAL_EN);
	writel(cci_mode, sea.csram + OFFS_CCI_MODE);
	mb();	/* the firmware reads all of this on the next command */
}

static int sea_block(unsigned int cpu)
{
	return cpu < 6 ? LL : L;
}

static const int first_cpu[] = { [LL] = 0, [L] = 6 };

static int sea_verify(struct cpufreq_policy_data *policy)
{
	int b = sea_block(policy->cpu);

	/* the fastest step of the A76 was this one, and who limits it to that means the fastest */
	if (b == L && policy->max == 2050000)
		policy->max = opps[L][0].mhz * 1000;
	if (!low_steps) {
		policy->min = max(policy->min, opps[b][LOW - 1].mhz * 1000U);
		policy->max = max(policy->max, policy->min);
	} else if (policy->min == opps[b][LOW - 1].mhz * 1000U) {
		/* likewise: Android's power service puts back the slowest step it found at boot */
		policy->min = opps[b][LOW].mhz * 1000;
	}
	return cpufreq_generic_frequency_table_verify(policy);
}

static int sea_target_index(struct cpufreq_policy *policy, unsigned int index)
{
	writel(index, sea.csram + OFFS_WANT(sea_block(policy->cpu)));
	return 0;
}

/* in and out of use, with the policies before or after: see sea_verify() */
static void sea_use_low(int on)
{
	low_steps = 0;
	if (!on) {
		cpufreq_update_policy(first_cpu[LL]);
		cpufreq_update_policy(first_cpu[L]);
		sea_new_cci();
		msleep(20);	/* the firmware looks every ms */
	}
	low_steps = on;
	sea_swap_low();
	if (on) {
		usleep_range(5000, 6000);
		sea_new_cci();
		cpufreq_update_policy(first_cpu[LL]);
		cpufreq_update_policy(first_cpu[L]);
	}
}

static void sea_low_gone(struct work_struct *work)
{
	guard(mutex)(&sea_param_lock);
	if (!low_steps)
		return;
	sea_use_low(0);
	dev_warn(sea.dev, "300 MHz lost its divider in sleep, no longer used\n");
}
static DECLARE_WORK(sea_low_work, sea_low_gone);

/* the scheduler holds its locks when it changes the clock, so not straight from there */
static void sea_low_kick(struct irq_work *work)
{
	schedule_work(&sea_low_work);
}
static DEFINE_IRQ_WORK(sea_low_irq, sea_low_kick);

/* the A55 is about to leave its last entry */
static void sea_check_low(void)
{
	if (!low_steps || (readl(sea.csram + OFFS_CUR(LL)) & (NR_OPP - 1)) != LOW)
		return;
	if (FIELD_GET(CLK_DIV, readl(sea.mcucfg + blocks[LL].div)) == 10)
		low_kept++;
	else if (!low_lost++)
		irq_work_queue(&sea_low_irq);
}

static unsigned int sea_fast_switch(struct cpufreq_policy *policy, unsigned int freq)
{
	unsigned int i = cpufreq_table_find_index_dl(policy, freq, false);
	int b = sea_block(policy->cpu);

	if (b == LL && i != LOW)
		sea_check_low();
	writel_relaxed(i, sea.csram + OFFS_WANT(b));
	return policy->freq_table[i].frequency;
}

static unsigned int sea_get(unsigned int cpu)
{
	int b = sea_block(cpu);

	return sea_opp(b, readl(sea.csram + OFFS_CUR(b)) & (NR_OPP - 1))->mhz * 1000;
}

static int sea_init(struct cpufreq_policy *policy)
{
	int b = sea_block(policy->cpu), cpu, i, ret;
	struct dev_pm_opp_data opp = {};
	struct device *dev;

	for_each_possible_cpu(cpu)
		if (sea_block(cpu) == b)
			cpumask_set_cpu(cpu, policy->cpus);
	policy->freq_table = sea.table[b];
	policy->cpuinfo.transition_latency = NSEC_PER_MSEC;
	policy->transition_delay_us = USEC_PER_MSEC;	/* the firmware looks every ms */
	policy->fast_switch_possible = true;
	policy->dvfs_possible_from_any_cpu = true;
	/* begin where the boot loader left the cluster, not at the fastest entry */
	for (i = 0; i < NR_OPP - 1 && opps[b][i].mhz > sea_pll(b); i++)
		;
	writel(i, sea.csram + OFFS_WANT(b));
	ret = sea_send(CMD_CLUSTER, b, 1);
	if (ret)
		return ret;
	sea.running[b] = true;
	scoped_guard(mutex, &weak_lock)
		if (freq_qos_add_request(&policy->constraints, &sea.weak_max[b], FREQ_QOS_MAX,
					 weak_khz[weak_level][b]) < 0)
			dev_warn(sea.dev, "no limit for a weak battery\n");
	if (b == L) {
		ret = freq_qos_add_request(&policy->constraints, &sea.a76_max, FREQ_QOS_MAX,
					   a76_max_khz);
		if (ret < 0) {
			scoped_guard(mutex, &weak_lock)
				if (freq_qos_request_active(&sea.weak_max[b]))
					freq_qos_remove_request(&sea.weak_max[b]);
			sea_send(CMD_CLUSTER, b, 0);
			sea.running[b] = false;
			return ret;
		}
	}
	/*
	 * The energy model and with it the cooling need the same entries: the fastest one they
	 * know is the fastest the thermal framework ever lets through. Those of the device tree
	 * are MediaTek's.
	 */
	dev = get_cpu_device(first_cpu[b]);	/* the same one in sea_exit() */
	for (i = 0; dev && i < NR_OPP; i++) {
		opp.freq = opps[b][i].mhz * 1000000UL;
		opp.u_volt = 500000 + 6250 * opps[b][i].volt;
		if (dev_pm_opp_add_dynamic(dev, &opp))
			dev_info(sea.dev, "no operating point for %u MHz\n", opps[b][i].mhz);
	}
	return 0;
}

/* the last core of the cluster goes: suspend or hotplug */
static void sea_exit(struct cpufreq_policy *policy)
{
	int b = sea_block(policy->cpu);
	struct device *dev = get_cpu_device(first_cpu[b]);

	if (sea.running[b])
		sea_send(CMD_CLUSTER, b, 0);
	sea.running[b] = false;
	scoped_guard(mutex, &weak_lock)
		if (freq_qos_request_active(&sea.weak_max[b]))
			freq_qos_remove_request(&sea.weak_max[b]);
	if (b == L)
		freq_qos_remove_request(&sea.a76_max);
	if (dev)
		dev_pm_opp_remove_all_dynamic(dev);
}

static void sea_register_em(struct cpufreq_policy *policy)
{
	struct device *dev = get_cpu_device(policy->cpu);

	if (dev && dev_pm_opp_get_opp_count(dev) > 0)
		dev_pm_opp_of_register_em(dev, policy->related_cpus);
}

/* asked for, taken by the firmware, set in the PLL, counted; then the voltages */
static ssize_t show_real_clock(struct cpufreq_policy *policy, char *buf)
{
	int b = sea_block(policy->cpu), i, ret, r = b == L ? 2 : 0, uv[2];
	u32 want = readl(sea.csram + OFFS_WANT(b)) & (NR_OPP - 1), cur;
	unsigned int mhz = 0, max = 0;

	/* the first rounds wake the core up */
	for (i = 0; i < 5; i++) {
		ret = smp_call_function_single(policy->cpu, sea_count, &mhz, 1);
		if (ret)
			return ret;
		max = max(max, mhz);
	}
	cur = readl(sea.csram + OFFS_CUR(b)) & (NR_OPP - 1);
	for (i = 0; i < 2; i++)
		uv[i] = IS_ERR_OR_NULL(sea.supply[r + i]) ? 0 :
			regulator_get_voltage(sea.supply[r + i]) / 1000;
	return sysfs_emit(buf,
		"want=%u firmware=%u pll=%u real=%u mv=%d sram_mv=%d imax=%u mpmm=%#x con1=%#x div=%#x\n",
		sea_opp(b, want)->mhz, sea_opp(b, cur)->mhz, sea_pll(b), max, uv[0], uv[1],
		readl(sea.csram + OFFS_IMAX_EN), readl(sea.mcucfg + 0xcd10),
		readl(sea.apmixed + blocks[b].pll), readl(sea.mcucfg + blocks[b].div));
}
cpufreq_freq_attr_ro(real_clock);

static struct freq_attr *sea_attrs[] = { &real_clock, NULL };

/*
 * Something in Android that wrote the old limit into scaling_max_freq, as power services and
 * tuning apps do when they start, meant "as fast as it goes", and would keep it there.
 */
static void sea_follow_max(int old)
{
	struct cpufreq_policy *policy = cpufreq_cpu_get(6);

	if (!policy)
		return;
	if (policy->max_freq_req && freq_qos_request_active(policy->max_freq_req) &&
	    policy->max_freq_req->pnode.prio == old)
		freq_qos_update_request(policy->max_freq_req, a76_max_khz);
	cpufreq_cpu_put(policy);
}

/* the parameters take effect at once when the driver runs, else when it starts */
static int sea_param_set(const char *val, const struct kernel_param *kp)
{
	int old = *(int *)kp->arg, ret;

	guard(mutex)(&sea_param_lock);
	ret = param_set_int(val, kp);
	if (ret)
		return ret;
	/* 2050 MHz was the fastest entry, and who writes it means that */
	if (a76_max_khz == 2050000)
		a76_max_khz = opps[L][0].mhz * 1000;
	a76_max_khz = min_t(int, a76_max_khz, opps[L][0].mhz * 1000);
	if (a76_max_khz < 774000 || imax < -1 || imax > 2 || cci_mode < 0 || cci_mode > 1 ||
	    low_steps < 0 || low_steps > 1 || low_mv < 550 || low_mv > 600 ||
	    cci_min < 400 || cci_min > cci_max || cci_max > 1400 ||
	    min3(volt_offset[LL], volt_offset[L], volt_offset[CCI]) < -100 ||
	    max3(volt_offset[LL], volt_offset[L], volt_offset[CCI]) > 50) {
		*(int *)kp->arg = old;
		return -EINVAL;
	}
	if (!sea.ready)
		return 0;

	if (kp->arg == &a76_max_khz) {
		if (freq_qos_request_active(&sea.a76_max))
			ret = freq_qos_update_request(&sea.a76_max, a76_max_khz);
		if (ret >= 0)
			sea_follow_max(old);
		return min(ret, 0);
	}
	if (kp->arg == &imax && imax >= 0) {
		writel(imax, sea.csram + OFFS_IMAX_EN);
		writel(1, sea.csram + OFFS_IMAX_CHANGE);
	}
	if (kp->arg == &cci_mode || kp->arg == &cci_min || kp->arg == &cci_max)
		sea_new_cci();
	if (kp->arg == &low_steps && low_steps != old) {
		if (low_steps && low_lost) {
			low_steps = 0;
			return -EIO;
		}
		sea_use_low(low_steps);
	}
	if (kp->arg == &low_mv && low_mv != old) {
		sea_new_volt(LL);
		sea_new_volt(CCI);
	}
	if (kp->arg >= (void *)volt_offset && kp->arg < (void *)(volt_offset + NR_BLOCK) &&
	    *(int *)kp->arg != old) {
		sea_new_volt((int *)kp->arg - volt_offset);
		dev_info(sea.dev, "voltage of the %s %+d mV\n",
			 blocks[(int *)kp->arg - volt_offset].name, *(int *)kp->arg);
	}
	return 0;
}

static const struct kernel_param_ops sea_param_ops = {
	.set = sea_param_set,
	.get = param_get_int,
};
module_param_cb(a76_max_khz, &sea_param_ops, &a76_max_khz, 0644);
MODULE_PARM_DESC(a76_max_khz, "fastest clock of the A76 in use, 2060000 and above for all there is");
module_param_cb(imax, &sea_param_ops, &imax, 0644);
MODULE_PARM_DESC(imax, "current limiter: -1 as the device tree says, 0 off, 1 on, 2 MPMM");
module_param_cb(cci_mode, &sea_param_ops, &cci_mode, 0644);
MODULE_PARM_DESC(cci_mode, "interconnect: 0 normal, 1 performance");
module_param_cb(cci_min, &sea_param_ops, &cci_min, 0644);
MODULE_PARM_DESC(cci_min, "slowest clock of the interconnect, 400 to 1400 MHz");
module_param_cb(cci_max, &sea_param_ops, &cci_max, 0644);
MODULE_PARM_DESC(cci_max, "fastest clock of the interconnect, 400 to 1400 MHz");
module_param_cb(low_steps, &sea_param_ops, &low_steps, 0644);
MODULE_PARM_DESC(low_steps, "use 300 MHz on the A55, 500 on the A76 and 400 on the interconnect");
module_param_cb(low_mv, &sea_param_ops, &low_mv, 0644);
MODULE_PARM_DESC(low_mv, "voltage of the A55 at 300 MHz and the interconnect at 400, 550 to 600");
module_param(low_kept, uint, 0444);
MODULE_PARM_DESC(low_kept, "how often the A55 left 300 MHz with the divider as it was set");
module_param(low_lost, uint, 0444);
MODULE_PARM_DESC(low_lost, "and how often without it; one is enough to give that entry up");
module_param_cb(a55_mv, &sea_param_ops, &volt_offset[LL], 0644);
MODULE_PARM_DESC(a55_mv, "mV added to the voltages of the A55, -100 to 50");
module_param_cb(a76_mv, &sea_param_ops, &volt_offset[L], 0644);
MODULE_PARM_DESC(a76_mv, "mV added to the voltages of the A76, -100 to 50");
module_param_cb(cci_mv, &sea_param_ops, &volt_offset[CCI], 0644);
MODULE_PARM_DESC(cci_mv, "mV added to the voltages of the interconnect, -100 to 50");

/*
 * The same under the names of the stock kernels, which tuning apps know. There a voltage is
 * in steps of 6.25 mV.
 */
static const struct sea_node {
	const char *dir, *name;
	int *value;
	bool steps;
} sea_nodes[] = {
	{ "eem/EEM_DET_L", "eem_offset", &volt_offset[LL], true },
	{ "eem/EEM_DET_B", "eem_offset", &volt_offset[L], true },
	{ "eem/EEM_DET_CCI", "eem_offset", &volt_offset[CCI], true },
	{ "cpufreq", "cpufreq_cci_mode", &cci_mode },
};

static ssize_t sea_node_read(struct file *file, char __user *to, size_t n, loff_t *pos)
{
	const struct sea_node *node = pde_data(file_inode(file));
	char buf[16];
	int v = *node->value;

	return simple_read_from_buffer(to, n, pos, buf, scnprintf(buf, sizeof(buf), "%d\n",
				       node->steps ? DIV_ROUND_CLOSEST(v * 100, 625) : v));
}

static ssize_t sea_node_write(struct file *file, const char __user *from, size_t n, loff_t *pos)
{
	const struct sea_node *node = pde_data(file_inode(file));
	struct kernel_param kp = { .arg = node->value };
	char buf[16];
	int v, ret;

	ret = kstrtoint_from_user(from, n, 0, &v);
	if (ret)
		return ret;
	if (node->steps)
		v = clamp(v, -16, 8) * 625 / 100;
	scnprintf(buf, sizeof(buf), "%d", v);
	ret = sea_param_set(buf, &kp);
	return ret ? ret : n;
}

static const struct proc_ops sea_node_ops = {
	.proc_read = sea_node_read,
	.proc_write = sea_node_write,
	.proc_lseek = default_llseek,
};

static void sea_nodes_add(void)
{
	struct proc_dir_entry *dir;
	int i;

	proc_mkdir("eem", NULL);
	for (i = 0; i < ARRAY_SIZE(sea_nodes); i++) {
		dir = proc_mkdir(sea_nodes[i].dir, NULL);
		if (dir)
			proc_create_data(sea_nodes[i].name, 0644, dir, &sea_node_ops,
					 (void *)&sea_nodes[i]);
	}
}

static struct cpufreq_driver sea_cpufreq = {
	.name = "sea-cpufreq",
	.flags = CPUFREQ_HAVE_GOVERNOR_PER_POLICY | CPUFREQ_IS_COOLING_DEV,
	.init = sea_init,
	.exit = sea_exit,
	.verify = sea_verify,
	.target_index = sea_target_index,
	.fast_switch = sea_fast_switch,
	.get = sea_get,
	.register_em = sea_register_em,
	.attr = sea_attrs,
};

static void __iomem *sea_map(const char *compatible, int index)
{
	struct device_node *np = of_find_compatible_node(NULL, NULL, compatible);
	void __iomem *base = np ? of_iomap(np, index) : NULL;

	of_node_put(np);
	return base;
}

/* the log of a crash should tell what the clocks were */
static int sea_panic(struct notifier_block *nb, unsigned long event, void *unused)
{
	u32 ll = readl(sea.csram + OFFS_CUR(LL)) & (NR_OPP - 1);
	u32 l = readl(sea.csram + OFFS_CUR(L)) & (NR_OPP - 1);

	pr_emerg("sea_cpufreq: A55 %u MHz %+d mV, A76 %u MHz %+d mV, limit %d\n",
		 opps[LL][ll].mhz, volt_offset[LL], opps[L][l].mhz, volt_offset[L], a76_max_khz);
	return NOTIFY_DONE;
}

static struct notifier_block sea_panic_nb = { .notifier_call = sea_panic };

static int sea_cpufreq_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct device_node *np;
	struct task_struct *task;
	u32 mode = 1;
	int b, i, ret;

	sea.dev = dev;
	if (!is_sspm_ready())
		return dev_err_probe(dev, -ENODEV, "the SSPM is not running\n");
	for (i = 0; i < 4; i++)
		sea.supply[i] = devm_regulator_get_optional(dev, supplies[i]);
	sea.csram = sea_map("mediatek,mt6781-dvfsp", 1);
	sea.apmixed = sea_map("mediatek,mt6781-apmixed", 0);
	sea.mcucfg = sea_map("mediatek,mcucfg", 0);
	if (!sea.csram || !sea.apmixed || !sea.mcucfg)
		return -ENOMEM;
	np = of_find_compatible_node(NULL, NULL, "mediatek,mt6781-dvfsp");
	of_property_read_u32(np, "imax_state", &mode);
	of_node_put(np);
	if (imax >= 0)
		mode = imax;
	sea_show("before");

	ret = mtk_ipi_register(&sspm_ipidev, CH_CMD, NULL, NULL, &sea.ack);
	if (!ret)
		ret = mtk_ipi_register(&sspm_ipidev, CH_REPORT, NULL, NULL, sea.report);
	if (ret)
		return dev_err_probe(dev, -EIO, "SSPM channel: %d\n", ret);
	task = kthread_run(sea_reports, NULL, "sea-cpufreq");
	if (IS_ERR(task))
		return PTR_ERR(task);

	sea_fill_tables(mode);
	ret = sea_send(CMD_INIT_TABLE, 0, 0);
	if (ret)
		return ret;
	ret = sea_send(CMD_INIT, 0, 0);
	if (ret)
		return ret;
	writel(1, sea.csram + OFFS_SCHED_OFF);
	sea_show("tables sent");

	for (b = LL; b <= L; b++) {
		for (i = 0; i < NR_OPP; i++) {
			sea.table[b][i].driver_data = i;
			sea.table[b][i].frequency = opps[b][i].mhz * 1000;
		}
		sea.table[b][i].frequency = CPUFREQ_TABLE_END;
	}
	ret = cpufreq_register_driver(&sea_cpufreq);
	sea.ready = !ret;
	if (!ret) {
		sea_battery_weak_register(&sea_weak_nb);
		atomic_notifier_chain_register(&panic_notifier_list, &sea_panic_nb);
		sea_nodes_add();
	}
	msleep(50);
	sea_show(ret ? "failed" : "running");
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
