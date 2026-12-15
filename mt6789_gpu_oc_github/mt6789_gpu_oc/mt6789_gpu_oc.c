// SPDX-License-Identifier: GPL-2.0
/*
 * mt6789_gpu_oc.c - Runtime GPU Overclock Module for Samsung SM-A155F (MT6789)
 *
 * Target kernel: 6.12.69-android16-6-abA155FXXUCFZJ4-4k
 * Driver target: mtk_gpufreq_mt6789.ko (38 working OPPs, stock top = 1003 MHz)
 *
 * Patches the live gpufreq working OPP table in RAM at insmod time and
 * restores the original stock OPPs on rmmod.
 */

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/init.h>
#include <linux/kprobes.h>
#include <linux/types.h>

MODULE_LICENSE("GPL");
MODULE_AUTHOR("Custom MT6789 OC");
MODULE_DESCRIPTION("Runtime GPU OPP overclock module for MT6789 (SM-A155F)");
MODULE_VERSION("1.0");

/* User-configurable parameters at insmod time */
static unsigned int max_freq = 1100000; /* kHz: default 1100 MHz (1.10 GHz) */
module_param(max_freq, uint, 0444);
MODULE_PARM_DESC(max_freq, "Target max GPU frequency in kHz (1003000 - 1250000)");

static unsigned int max_volt = 80000;   /* 10uV: default 800.00 mV */
module_param(max_volt, uint, 0444);
MODULE_PARM_DESC(max_volt, "Target max VGPU in 10uV units (74375 - 92500)");

/* Exact 24-byte layout verified from mtk_gpufreq_mt6789.ko g_default_gpu */
struct gpufreq_opp_info {
	unsigned int freq;   /* kHz */
	unsigned int volt;   /* 10uV (e.g. 80000 = 800.00 mV) */
	unsigned int vsram;  /* 10uV (must be >= 75000 and >= volt) */
	unsigned int posdiv; /* PLL post-divider (1 for >= 962 MHz) */
	unsigned int margin; /* 10uV (625 = 6.25 mV) */
	unsigned int power;  /* mW */
};

typedef unsigned long (*kallsyms_lookup_name_t)(const char *name);
typedef struct gpufreq_opp_info *(*get_working_table_t)(void);
typedef int (*get_opp_num_t)(void);

static struct gpufreq_opp_info saved_top4[4];
static struct gpufreq_opp_info *live_table;
static bool patched;

static unsigned long resolve_sym(const char *name)
{
	static kallsyms_lookup_name_t kln;
	struct kprobe kp = { .symbol_name = "kallsyms_lookup_name" };

	if (!kln) {
		if (register_kprobe(&kp) < 0)
			return 0;
		kln = (kallsyms_lookup_name_t)kp.addr;
		unregister_kprobe(&kp);
	}
	return kln ? kln(name) : 0;
}

/* Round voltage up to nearest 625 (6.25 mV PMIC step) */
static unsigned int align_pmic_step(unsigned int v)
{
	return ((v + 624) / 625) * 625;
}

static int __init mt6789_gpu_oc_init(void)
{
	get_working_table_t fn_get_table;
	get_opp_num_t fn_get_num;
	int opp_num, i;
	unsigned int base_freq, base_volt, freq_step, volt_step;

	if (max_freq < 1003000 || max_freq > 1250000) {
		pr_err("mt6789_gpu_oc: max_freq=%u out of safe bounds (1003000..1250000 kHz)\n",
		       max_freq);
		return -EINVAL;
	}

	if (max_volt < 74375 || max_volt > 92500) {
		pr_err("mt6789_gpu_oc: max_volt=%u out of safe bounds (74375..92500)\n",
		       max_volt);
		return -EINVAL;
	}

	fn_get_table = (get_working_table_t)resolve_sym("__gpufreq_get_working_table_gpu");
	fn_get_num   = (get_opp_num_t)resolve_sym("__gpufreq_get_opp_num_gpu");

	if (!fn_get_table || !fn_get_num) {
		pr_err("mt6789_gpu_oc: failed to resolve mtk_gpufreq_mt6789 symbols\n");
		return -ENOENT;
	}

	opp_num = fn_get_num();
	live_table = fn_get_table();
	if (!live_table || opp_num < 10) {
		pr_err("mt6789_gpu_oc: invalid working table (ptr=%p, num=%d)\n",
		       live_table, opp_num);
		return -EFAULT;
	}

	/* Sanity check against stock SM-A155F table ([0]=1003000, [4]=948000) */
	if (live_table[0].freq != 1003000 || live_table[4].freq != 948000) {
		pr_err("mt6789_gpu_oc: unexpected stock table ([0]=%u, [4]=%u), aborting\n",
		       live_table[0].freq, live_table[4].freq);
		return -EINVAL;
	}

	/* Save original top 4 entries for clean rmmod restore */
	for (i = 0; i < 4; i++)
		saved_top4[i] = live_table[i];

	/* Smoothly ramp OPP[3..0] from OPP[4] (948 MHz) up to max_freq / max_volt */
	base_freq = live_table[4].freq; /* 948000 kHz */
	base_volt = live_table[4].volt; /* 72500 (725.00 mV) */
	freq_step = (max_freq - base_freq) / 4;
	volt_step = (max_volt > base_volt) ? ((max_volt - base_volt) / 4) : 0;

	for (i = 3; i >= 0; i--) {
		unsigned int step = 4 - i;
		unsigned int f = (i == 0) ? max_freq : (base_freq + freq_step * step);
		unsigned int v = (i == 0) ? align_pmic_step(max_volt)
					  : align_pmic_step(base_volt + volt_step * step);

		live_table[i].freq = f;
		live_table[i].volt = v;
		live_table[i].vsram = (v > 75000) ? v : 75000;
		live_table[i].posdiv = 1; /* >= 962 MHz uses posdiv = 1 */
	}

	patched = true;
	pr_info("mt6789_gpu_oc: patched GPU OPP[0] -> %u kHz @ %u (vsram %u)\n",
		live_table[0].freq, live_table[0].volt, live_table[0].vsram);

	return 0;
}

static void __exit mt6789_gpu_oc_exit(void)
{
	int i;

	if (patched && live_table) {
		for (i = 0; i < 4; i++)
			live_table[i] = saved_top4[i];
		pr_info("mt6789_gpu_oc: restored stock GPU OPP table (top=%u kHz)\n",
			live_table[0].freq);
	}
}

module_init(mt6789_gpu_oc_init);
module_exit(mt6789_gpu_oc_exit);
