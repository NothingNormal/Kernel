// SPDX-License-Identifier: GPL-2.0
/*
 * drivers/cpufreq/cpufreq_elementalx.c
 *
 * ElementalX-inspired DBS CPUFreq governor adapted cleanly to Linux 4.14
 * dbs_governor infrastructure (per-policy sysfs, hotplug-safe).
 *
 * Exposes per-policy sysfs parameters:
 *   sampling_rate, up_threshold, down_differential, active_floor_freq,
 *   sampling_down_factor, gboost, powersave, ignore_nice_load, io_is_busy
 */

#include <linux/slab.h>
#include "cpufreq_governor.h"

#define EX_DEF_UP_THRESHOLD		90
#define EX_DEF_DOWN_DIFFERENTIAL	20
#define EX_DEF_SAMPLING_DOWN_FACTOR	1
#define EX_MAX_SAMPLING_DOWN_FACTOR	20
#define EX_DEF_GBOOST			1
#define EX_DEF_POWERSAVE		0

struct ex_policy_dbs_info {
	struct policy_dbs_info policy_dbs;
	unsigned int prev_load;
	unsigned int down_skip;
	unsigned int requested_freq;
};

static inline struct ex_policy_dbs_info *to_ex_info(struct policy_dbs_info *policy_dbs)
{
	return container_of(policy_dbs, struct ex_policy_dbs_info, policy_dbs);
}

struct ex_dbs_tuners {
	unsigned int down_differential;
	unsigned int active_floor_freq;
	unsigned int gboost;
	unsigned int powersave;
};

static unsigned int ex_dbs_update(struct cpufreq_policy *policy)
{
	struct policy_dbs_info *policy_dbs = policy->governor_data;
	struct ex_policy_dbs_info *dbs_info = to_ex_info(policy_dbs);
	struct dbs_data *dbs_data = policy_dbs->dbs_data;
	struct ex_dbs_tuners *tuners = dbs_data->tuners;
	unsigned int load = dbs_update(policy);
	unsigned int prev_load = dbs_info->prev_load;
	unsigned int avg_load = (load + prev_load) >> 1;
	unsigned int up_thresh = dbs_data->up_threshold;
	unsigned int down_diff = tuners->down_differential;
	unsigned int floor_freq = tuners->active_floor_freq;
	unsigned int target_freq = policy->cur;

	dbs_info->prev_load = load;

	if (load >= up_thresh) {
		dbs_info->down_skip = 0;

		if (tuners->gboost && (load >= 95 || load > prev_load + 20)) {
			if (tuners->powersave)
				target_freq = policy->cur +
					      ((policy->max - policy->cur) >> 1);
			else
				target_freq = policy->max;
		} else {
			unsigned int step = (policy->max - policy->min) / 8;

			if (!step)
				step = 1;
			target_freq = policy->cur +
				      (tuners->powersave ? step : (step << 1));
		}

		target_freq = clamp(target_freq, policy->min, policy->max);
		if (target_freq != policy->cur) {
			__cpufreq_driver_target(policy, target_freq,
						CPUFREQ_RELATION_H);
			dbs_info->requested_freq = target_freq;
		}
		return dbs_data->sampling_rate;
	}

	if (++dbs_info->down_skip < dbs_data->sampling_down_factor)
		return dbs_data->sampling_rate;
	dbs_info->down_skip = 0;

	if (avg_load < (up_thresh > down_diff ? up_thresh - down_diff : 10)) {
		unsigned int denom = up_thresh > (down_diff >> 1) ?
				     (up_thresh - (down_diff >> 1)) : 10;

		target_freq = (policy->max * avg_load) / denom;
		if (floor_freq && load >= 15 && target_freq < floor_freq)
			target_freq = floor_freq;
		target_freq = clamp(target_freq, policy->min, policy->max);

		if (target_freq != policy->cur) {
			__cpufreq_driver_target(policy, target_freq,
						CPUFREQ_RELATION_L);
			dbs_info->requested_freq = target_freq;
		}
	} else if (floor_freq && load >= 15 && policy->cur < floor_freq) {
		target_freq = clamp(floor_freq, policy->min, policy->max);
		__cpufreq_driver_target(policy, target_freq, CPUFREQ_RELATION_L);
		dbs_info->requested_freq = target_freq;
	}

	return dbs_data->sampling_rate;
}

/************************** sysfs interface ************************/

static ssize_t store_up_threshold(struct gov_attr_set *attr_set,
				  const char *buf, size_t count)
{
	struct dbs_data *dbs_data = to_dbs_data(attr_set);
	struct ex_dbs_tuners *tuners = dbs_data->tuners;
	unsigned int input;

	if (kstrtouint(buf, 10, &input) || input > 100 ||
	    input <= tuners->down_differential)
		return -EINVAL;

	dbs_data->up_threshold = input;
	return count;
}

static ssize_t store_down_differential(struct gov_attr_set *attr_set,
				       const char *buf, size_t count)
{
	struct dbs_data *dbs_data = to_dbs_data(attr_set);
	struct ex_dbs_tuners *tuners = dbs_data->tuners;
	unsigned int input;

	if (kstrtouint(buf, 10, &input) || input >= dbs_data->up_threshold)
		return -EINVAL;

	tuners->down_differential = input;
	return count;
}

static ssize_t store_active_floor_freq(struct gov_attr_set *attr_set,
				       const char *buf, size_t count)
{
	struct dbs_data *dbs_data = to_dbs_data(attr_set);
	struct ex_dbs_tuners *tuners = dbs_data->tuners;
	unsigned int input;

	if (kstrtouint(buf, 10, &input))
		return -EINVAL;

	tuners->active_floor_freq = input;
	return count;
}

static ssize_t store_sampling_down_factor(struct gov_attr_set *attr_set,
					  const char *buf, size_t count)
{
	struct dbs_data *dbs_data = to_dbs_data(attr_set);
	unsigned int input;

	if (kstrtouint(buf, 10, &input) || input < 1 ||
	    input > EX_MAX_SAMPLING_DOWN_FACTOR)
		return -EINVAL;

	dbs_data->sampling_down_factor = input;
	return count;
}

static ssize_t store_gboost(struct gov_attr_set *attr_set,
			    const char *buf, size_t count)
{
	struct dbs_data *dbs_data = to_dbs_data(attr_set);
	struct ex_dbs_tuners *tuners = dbs_data->tuners;
	unsigned int input;

	if (kstrtouint(buf, 10, &input))
		return -EINVAL;

	tuners->gboost = !!input;
	return count;
}

static ssize_t store_powersave(struct gov_attr_set *attr_set,
			       const char *buf, size_t count)
{
	struct dbs_data *dbs_data = to_dbs_data(attr_set);
	struct ex_dbs_tuners *tuners = dbs_data->tuners;
	unsigned int input;

	if (kstrtouint(buf, 10, &input))
		return -EINVAL;

	tuners->powersave = !!input;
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
gov_show_one_common(up_threshold);
gov_show_one_common(sampling_down_factor);
gov_show_one_common(ignore_nice_load);
gov_show_one_common(io_is_busy);
gov_show_one(ex, down_differential);
gov_show_one(ex, active_floor_freq);
gov_show_one(ex, gboost);
gov_show_one(ex, powersave);

gov_attr_rw(sampling_rate);
gov_attr_rw(up_threshold);
gov_attr_rw(down_differential);
gov_attr_rw(active_floor_freq);
gov_attr_rw(sampling_down_factor);
gov_attr_rw(gboost);
gov_attr_rw(powersave);
gov_attr_rw(ignore_nice_load);
gov_attr_rw(io_is_busy);

static struct attribute *ex_attributes[] = {
	&sampling_rate.attr,
	&up_threshold.attr,
	&down_differential.attr,
	&active_floor_freq.attr,
	&sampling_down_factor.attr,
	&gboost.attr,
	&powersave.attr,
	&ignore_nice_load.attr,
	&io_is_busy.attr,
	NULL
};

/************************** governor hooks ************************/

static struct policy_dbs_info *ex_alloc(void)
{
	struct ex_policy_dbs_info *dbs_info;

	dbs_info = kzalloc(sizeof(*dbs_info), GFP_KERNEL);
	return dbs_info ? &dbs_info->policy_dbs : NULL;
}

static void ex_free(struct policy_dbs_info *policy_dbs)
{
	kfree(to_ex_info(policy_dbs));
}

static int ex_init(struct dbs_data *dbs_data)
{
	struct ex_dbs_tuners *tuners;

	tuners = kzalloc(sizeof(*tuners), GFP_KERNEL);
	if (!tuners)
		return -ENOMEM;

	tuners->down_differential = EX_DEF_DOWN_DIFFERENTIAL;
	tuners->active_floor_freq = 0;
	tuners->gboost = EX_DEF_GBOOST;
	tuners->powersave = EX_DEF_POWERSAVE;

	dbs_data->up_threshold = EX_DEF_UP_THRESHOLD;
	dbs_data->sampling_down_factor = EX_DEF_SAMPLING_DOWN_FACTOR;
	dbs_data->ignore_nice_load = 0;
	dbs_data->io_is_busy = 1;
	dbs_data->tuners = tuners;
	return 0;
}

static void ex_exit(struct dbs_data *dbs_data)
{
	kfree(dbs_data->tuners);
}

static void ex_start(struct cpufreq_policy *policy)
{
	struct ex_policy_dbs_info *dbs_info = to_ex_info(policy->governor_data);

	dbs_info->prev_load = 0;
	dbs_info->down_skip = 0;
	dbs_info->requested_freq = policy->cur;
}

static struct dbs_governor ex_governor = {
	.gov = CPUFREQ_DBS_GOVERNOR_INITIALIZER("elementalx"),
	.kobj_type = { .default_attrs = ex_attributes },
	.gov_dbs_update = ex_dbs_update,
	.alloc = ex_alloc,
	.free = ex_free,
	.init = ex_init,
	.exit = ex_exit,
	.start = ex_start,
};

static int __init cpufreq_gov_elementalx_init(void)
{
	return cpufreq_register_governor(&ex_governor.gov);
}

static void __exit cpufreq_gov_elementalx_exit(void)
{
	cpufreq_unregister_governor(&ex_governor.gov);
}

MODULE_DESCRIPTION("'cpufreq_elementalx' - Dynamic responsive CPUFreq governor");
MODULE_LICENSE("GPL");

module_init(cpufreq_gov_elementalx_init);
module_exit(cpufreq_gov_elementalx_exit);
