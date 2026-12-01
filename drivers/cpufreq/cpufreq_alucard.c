// SPDX-License-Identifier: GPL-2.0
/*
 * drivers/cpufreq/cpufreq_alucard.c
 *
 * Alucard-inspired DBS CPUFreq governor adapted cleanly to Linux 4.14
 * dbs_governor infrastructure (per-policy sysfs, hotplug-safe).
 *
 * Steps cleanly through OPP table entries with separate thresholds and pump
 * step sizes below and above freq_responsiveness.
 *
 * Exposes per-policy sysfs parameters:
 *   sampling_rate, freq_responsiveness, inc_cpu_load_at_min_freq,
 *   inc_cpu_load, dec_cpu_load_at_min_freq, dec_cpu_load,
 *   pump_inc_step_at_min_freq, pump_inc_step,
 *   pump_dec_step_at_min_freq, pump_dec_step,
 *   ignore_nice_load, io_is_busy
 */

#include <linux/slab.h>
#include "cpufreq_governor.h"

#define AL_DEF_INC_LOAD_MIN		60
#define AL_DEF_INC_LOAD			75
#define AL_DEF_DEC_LOAD_MIN		45
#define AL_DEF_DEC_LOAD			65
#define AL_DEF_PUMP_INC_MIN		2
#define AL_DEF_PUMP_INC			1
#define AL_DEF_PUMP_DEC_MIN		2
#define AL_DEF_PUMP_DEC			1
#define AL_MAX_PUMP_STEP		6

struct al_policy_dbs_info {
	struct policy_dbs_info policy_dbs;
	unsigned int requested_freq;
};

static inline struct al_policy_dbs_info *to_al_info(struct policy_dbs_info *policy_dbs)
{
	return container_of(policy_dbs, struct al_policy_dbs_info, policy_dbs);
}

struct al_dbs_tuners {
	unsigned int freq_responsiveness;
	unsigned int inc_cpu_load_at_min_freq;
	unsigned int inc_cpu_load;
	unsigned int dec_cpu_load_at_min_freq;
	unsigned int dec_cpu_load;
	unsigned int pump_inc_step_at_min_freq;
	unsigned int pump_inc_step;
	unsigned int pump_dec_step_at_min_freq;
	unsigned int pump_dec_step;
};

static unsigned int al_step_freq(struct cpufreq_policy *policy,
				 unsigned int cur_freq, int steps)
{
	struct cpufreq_frequency_table *table = policy->freq_table;
	int idx, target, count = 0;

	if (!table) {
		unsigned int delta = (policy->max - policy->min) / 10;

		if (!delta)
			delta = 1;
		if (steps > 0)
			return min(policy->max, cur_freq + delta * steps);
		if (cur_freq > policy->min + delta * (-steps))
			return cur_freq - delta * (-steps);
		return policy->min;
	}

	while (table[count].frequency != CPUFREQ_TABLE_END)
		count++;
	if (!count)
		return cur_freq;

	idx = cpufreq_frequency_table_target(policy, cur_freq,
					     CPUFREQ_RELATION_C);
	target = idx;

	if (count > 1 && table[count - 1].frequency < table[0].frequency)
		steps = -steps;

	if (steps > 0) {
		while (steps > 0 && target + 1 < count) {
			target++;
			if (table[target].frequency != CPUFREQ_ENTRY_INVALID)
				steps--;
		}
	} else if (steps < 0) {
		while (steps < 0 && target > 0) {
			target--;
			if (table[target].frequency != CPUFREQ_ENTRY_INVALID)
				steps++;
		}
	}

	if (table[target].frequency == CPUFREQ_ENTRY_INVALID)
		return cur_freq;

	return clamp(table[target].frequency, policy->min, policy->max);
}

static unsigned int al_dbs_update(struct cpufreq_policy *policy)
{
	struct policy_dbs_info *policy_dbs = policy->governor_data;
	struct al_policy_dbs_info *dbs_info = to_al_info(policy_dbs);
	struct dbs_data *dbs_data = policy_dbs->dbs_data;
	struct al_dbs_tuners *tuners = dbs_data->tuners;
	unsigned int load = dbs_update(policy);
	unsigned int cur_freq = policy->cur;
	unsigned int inc_load, dec_load;
	unsigned int inc_step, dec_step;
	unsigned int next_freq = cur_freq;

	if (cur_freq < tuners->freq_responsiveness) {
		inc_load = tuners->inc_cpu_load_at_min_freq;
		dec_load = tuners->dec_cpu_load_at_min_freq;
		inc_step = tuners->pump_inc_step_at_min_freq;
		dec_step = tuners->pump_dec_step_at_min_freq;
	} else {
		inc_load = tuners->inc_cpu_load;
		dec_load = tuners->dec_cpu_load;
		inc_step = tuners->pump_inc_step;
		dec_step = tuners->pump_dec_step;
	}

	if (load >= inc_load && cur_freq < policy->max) {
		next_freq = al_step_freq(policy, cur_freq, (int)inc_step);
		if (next_freq != cur_freq) {
			__cpufreq_driver_target(policy, next_freq,
						CPUFREQ_RELATION_H);
			dbs_info->requested_freq = next_freq;
		}
	} else if (load < dec_load && cur_freq > policy->min) {
		next_freq = al_step_freq(policy, cur_freq, -(int)dec_step);
		if (next_freq != cur_freq) {
			__cpufreq_driver_target(policy, next_freq,
						CPUFREQ_RELATION_L);
			dbs_info->requested_freq = next_freq;
		}
	}

	return dbs_data->sampling_rate;
}

/************************** sysfs interface ************************/

static ssize_t store_freq_responsiveness(struct gov_attr_set *attr_set,
					 const char *buf, size_t count)
{
	struct dbs_data *dbs_data = to_dbs_data(attr_set);
	struct al_dbs_tuners *tuners = dbs_data->tuners;
	unsigned int input;

	if (kstrtouint(buf, 10, &input))
		return -EINVAL;

	tuners->freq_responsiveness = input;
	return count;
}

static ssize_t store_inc_cpu_load_at_min_freq(struct gov_attr_set *attr_set,
					      const char *buf, size_t count)
{
	struct dbs_data *dbs_data = to_dbs_data(attr_set);
	struct al_dbs_tuners *tuners = dbs_data->tuners;
	unsigned int input;

	if (kstrtouint(buf, 10, &input) || input < 10 || input > 100)
		return -EINVAL;

	tuners->inc_cpu_load_at_min_freq = input;
	return count;
}

static ssize_t store_inc_cpu_load(struct gov_attr_set *attr_set,
				  const char *buf, size_t count)
{
	struct dbs_data *dbs_data = to_dbs_data(attr_set);
	struct al_dbs_tuners *tuners = dbs_data->tuners;
	unsigned int input;

	if (kstrtouint(buf, 10, &input) || input < 10 || input > 100)
		return -EINVAL;

	tuners->inc_cpu_load = input;
	return count;
}

static ssize_t store_dec_cpu_load_at_min_freq(struct gov_attr_set *attr_set,
					      const char *buf, size_t count)
{
	struct dbs_data *dbs_data = to_dbs_data(attr_set);
	struct al_dbs_tuners *tuners = dbs_data->tuners;
	unsigned int input;

	if (kstrtouint(buf, 10, &input) || input > 95)
		return -EINVAL;

	tuners->dec_cpu_load_at_min_freq = input;
	return count;
}

static ssize_t store_dec_cpu_load(struct gov_attr_set *attr_set,
				  const char *buf, size_t count)
{
	struct dbs_data *dbs_data = to_dbs_data(attr_set);
	struct al_dbs_tuners *tuners = dbs_data->tuners;
	unsigned int input;

	if (kstrtouint(buf, 10, &input) || input > 95)
		return -EINVAL;

	tuners->dec_cpu_load = input;
	return count;
}

static ssize_t store_pump_inc_step_at_min_freq(struct gov_attr_set *attr_set,
					       const char *buf, size_t count)
{
	struct dbs_data *dbs_data = to_dbs_data(attr_set);
	struct al_dbs_tuners *tuners = dbs_data->tuners;
	unsigned int input;

	if (kstrtouint(buf, 10, &input) || input < 1 || input > AL_MAX_PUMP_STEP)
		return -EINVAL;

	tuners->pump_inc_step_at_min_freq = input;
	return count;
}

static ssize_t store_pump_inc_step(struct gov_attr_set *attr_set,
				   const char *buf, size_t count)
{
	struct dbs_data *dbs_data = to_dbs_data(attr_set);
	struct al_dbs_tuners *tuners = dbs_data->tuners;
	unsigned int input;

	if (kstrtouint(buf, 10, &input) || input < 1 || input > AL_MAX_PUMP_STEP)
		return -EINVAL;

	tuners->pump_inc_step = input;
	return count;
}

static ssize_t store_pump_dec_step_at_min_freq(struct gov_attr_set *attr_set,
					       const char *buf, size_t count)
{
	struct dbs_data *dbs_data = to_dbs_data(attr_set);
	struct al_dbs_tuners *tuners = dbs_data->tuners;
	unsigned int input;

	if (kstrtouint(buf, 10, &input) || input < 1 || input > AL_MAX_PUMP_STEP)
		return -EINVAL;

	tuners->pump_dec_step_at_min_freq = input;
	return count;
}

static ssize_t store_pump_dec_step(struct gov_attr_set *attr_set,
				   const char *buf, size_t count)
{
	struct dbs_data *dbs_data = to_dbs_data(attr_set);
	struct al_dbs_tuners *tuners = dbs_data->tuners;
	unsigned int input;

	if (kstrtouint(buf, 10, &input) || input < 1 || input > AL_MAX_PUMP_STEP)
		return -EINVAL;

	tuners->pump_dec_step = input;
	return count;
}

static ssize_t store_ignore_nice_load(struct gov_attr_set *attr_set,
				      const char *buf, size_t count)
{
	struct dbs_data *dbs_data = to_dbs_data(attr_set);
	unsigned int input;

	if (kstrtouint(buf, 10, &input))
		return -EINVAL;

	input = !!input;
	if (input == dbs_data->ignore_nice_load)
		return count;

	dbs_data->ignore_nice_load = input;
	gov_update_cpu_data(dbs_data);
	return count;
}

static ssize_t store_io_is_busy(struct gov_attr_set *attr_set,
				const char *buf, size_t count)
{
	struct dbs_data *dbs_data = to_dbs_data(attr_set);
	unsigned int input;

	if (kstrtouint(buf, 10, &input))
		return -EINVAL;

	dbs_data->io_is_busy = !!input;
	return count;
}

gov_show_one_common(sampling_rate);
gov_show_one_common(ignore_nice_load);
gov_show_one_common(io_is_busy);
gov_show_one(al, freq_responsiveness);
gov_show_one(al, inc_cpu_load_at_min_freq);
gov_show_one(al, inc_cpu_load);
gov_show_one(al, dec_cpu_load_at_min_freq);
gov_show_one(al, dec_cpu_load);
gov_show_one(al, pump_inc_step_at_min_freq);
gov_show_one(al, pump_inc_step);
gov_show_one(al, pump_dec_step_at_min_freq);
gov_show_one(al, pump_dec_step);

gov_attr_rw(sampling_rate);
gov_attr_rw(freq_responsiveness);
gov_attr_rw(inc_cpu_load_at_min_freq);
gov_attr_rw(inc_cpu_load);
gov_attr_rw(dec_cpu_load_at_min_freq);
gov_attr_rw(dec_cpu_load);
gov_attr_rw(pump_inc_step_at_min_freq);
gov_attr_rw(pump_inc_step);
gov_attr_rw(pump_dec_step_at_min_freq);
gov_attr_rw(pump_dec_step);
gov_attr_rw(ignore_nice_load);
gov_attr_rw(io_is_busy);

static struct attribute *al_attributes[] = {
	&sampling_rate.attr,
	&freq_responsiveness.attr,
	&inc_cpu_load_at_min_freq.attr,
	&inc_cpu_load.attr,
	&dec_cpu_load_at_min_freq.attr,
	&dec_cpu_load.attr,
	&pump_inc_step_at_min_freq.attr,
	&pump_inc_step.attr,
	&pump_dec_step_at_min_freq.attr,
	&pump_dec_step.attr,
	&ignore_nice_load.attr,
	&io_is_busy.attr,
	NULL
};

/************************** governor hooks ************************/

static struct policy_dbs_info *al_alloc(void)
{
	struct al_policy_dbs_info *dbs_info;

	dbs_info = kzalloc(sizeof(*dbs_info), GFP_KERNEL);
	return dbs_info ? &dbs_info->policy_dbs : NULL;
}

static void al_free(struct policy_dbs_info *policy_dbs)
{
	kfree(to_al_info(policy_dbs));
}

static int al_init(struct dbs_data *dbs_data)
{
	struct al_dbs_tuners *tuners;

	tuners = kzalloc(sizeof(*tuners), GFP_KERNEL);
	if (!tuners)
		return -ENOMEM;

	tuners->freq_responsiveness = 0;
	tuners->inc_cpu_load_at_min_freq = AL_DEF_INC_LOAD_MIN;
	tuners->inc_cpu_load = AL_DEF_INC_LOAD;
	tuners->dec_cpu_load_at_min_freq = AL_DEF_DEC_LOAD_MIN;
	tuners->dec_cpu_load = AL_DEF_DEC_LOAD;
	tuners->pump_inc_step_at_min_freq = AL_DEF_PUMP_INC_MIN;
	tuners->pump_inc_step = AL_DEF_PUMP_INC;
	tuners->pump_dec_step_at_min_freq = AL_DEF_PUMP_DEC_MIN;
	tuners->pump_dec_step = AL_DEF_PUMP_DEC;

	dbs_data->ignore_nice_load = 0;
	dbs_data->io_is_busy = 0;
	dbs_data->tuners = tuners;
	return 0;
}

static void al_exit(struct dbs_data *dbs_data)
{
	kfree(dbs_data->tuners);
}

static void al_start(struct cpufreq_policy *policy)
{
	struct policy_dbs_info *policy_dbs = policy->governor_data;
	struct al_policy_dbs_info *dbs_info = to_al_info(policy_dbs);
	struct al_dbs_tuners *tuners = policy_dbs->dbs_data->tuners;

	if (!tuners->freq_responsiveness)
		tuners->freq_responsiveness =
			cpufreq_driver_resolve_freq(policy,
				(policy->cpuinfo.max_freq * 55) / 100);
	dbs_info->requested_freq = policy->cur;
}

static struct dbs_governor al_governor = {
	.gov = CPUFREQ_DBS_GOVERNOR_INITIALIZER("alucard"),
	.kobj_type = { .default_attrs = al_attributes },
	.gov_dbs_update = al_dbs_update,
	.alloc = al_alloc,
	.free = al_free,
	.init = al_init,
	.exit = al_exit,
	.start = al_start,
};

static int __init cpufreq_gov_alucard_init(void)
{
	return cpufreq_register_governor(&al_governor.gov);
}

static void __exit cpufreq_gov_alucard_exit(void)
{
	cpufreq_unregister_governor(&al_governor.gov);
}

MODULE_DESCRIPTION("'cpufreq_alucard' - Step-based dynamic CPUFreq governor");
MODULE_LICENSE("GPL");

module_init(cpufreq_gov_alucard_init);
module_exit(cpufreq_gov_alucard_exit);
