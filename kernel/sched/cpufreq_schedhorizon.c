// SPDX-License-Identifier: GPL-2.0
/*
 * CPUFreq 'schedhorizon' governor — Multi-step scheduler-driven governor
 * combining an energy-efficient intermediate frequency plateau (efficient_freq
 * + up_delay) with responsive hispeed jumps for smooth daily operation.
 *
 * Exposes per-policy sysfs parameters:
 *   up_rate_limit_us, down_rate_limit_us, efficient_freq, up_delay,
 *   hispeed_freq, hispeed_load, util_margin, iowait_boost_enable
 */

#define pr_fmt(fmt) "cpufreq_schedhorizon: " fmt

#include <linux/cpufreq.h>
#include <linux/kthread.h>
#include <linux/math64.h>
#include <linux/slab.h>
#include <linux/sched/sysctl.h>
#include <uapi/linux/sched/types.h>
#include <trace/events/power.h>
#include "sched.h"

#define HOR_KTHREAD_PRIORITY		50
#define HOR_DEFAULT_UP_RATE_US		500
#define HOR_DEFAULT_DOWN_RATE_US	15000
#define HOR_DEFAULT_UP_DELAY_US		20000
#define HOR_DEFAULT_HISPEED_LOAD	85
#define HOR_DEFAULT_UTIL_MARGIN		125

struct hor_tunables {
	struct gov_attr_set attr_set;
	unsigned int up_rate_limit_us;
	unsigned int down_rate_limit_us;
	unsigned int efficient_freq;
	unsigned int up_delay;
	unsigned int hispeed_freq;
	unsigned int hispeed_load;
	unsigned int util_margin;
	bool iowait_boost_enable;
};

struct hor_policy {
	struct cpufreq_policy *policy;
	struct hor_tunables *tunables;
	struct list_head tunables_hook;

	raw_spinlock_t update_lock;
	u64 last_freq_update_time;
	u64 eff_plateau_start_time;
	s64 min_rate_limit_ns;
	s64 up_rate_delay_ns;
	s64 down_rate_delay_ns;
	s64 up_delay_ns;
	unsigned int next_freq;
	unsigned int cached_raw_freq;
	unsigned int prev_cached_raw_freq;

	struct irq_work irq_work;
	struct kthread_work work;
	struct mutex work_lock;
	struct kthread_worker worker;
	struct task_struct *thread;
	bool work_in_progress;
	bool need_freq_update;
};

struct hor_cpu {
	struct update_util_data update_util;
	struct hor_policy *h_policy;
	unsigned int cpu;

	bool iowait_boost_pending;
	unsigned int iowait_boost;
	unsigned int iowait_boost_max;
	u64 last_update;

	struct sched_walt_cpu_load walt_load;

	unsigned long util;
	unsigned long max;
	unsigned int flags;
#ifdef CONFIG_NO_HZ_COMMON
	unsigned long saved_idle_calls;
#endif
};

static DEFINE_PER_CPU(struct hor_cpu, hor_cpu);
static unsigned int hor_stale_ns;
static DEFINE_PER_CPU(struct hor_tunables *, hor_cached_tunables);
static struct hor_tunables *hor_global_tunables;
static DEFINE_MUTEX(hor_global_tunables_lock);
static DEFINE_MUTEX(hor_min_rate_lock);

static inline struct hor_tunables *to_hor_tunables(struct gov_attr_set *attr_set)
{
	return container_of(attr_set, struct hor_tunables, attr_set);
}

static void hor_update_min_rate_limit_ns(struct hor_policy *h_policy)
{
	mutex_lock(&hor_min_rate_lock);
	h_policy->min_rate_limit_ns = min(h_policy->up_rate_delay_ns,
					  h_policy->down_rate_delay_ns);
	mutex_unlock(&hor_min_rate_lock);
}

static bool hor_should_update_freq(struct hor_policy *h_policy, u64 time)
{
	s64 delta_ns;

	if (h_policy->policy->fast_switch_enabled &&
	    !cpufreq_can_do_remote_dvfs(h_policy->policy))
		return false;

	if (unlikely(h_policy->need_freq_update)) {
		h_policy->need_freq_update = false;
		h_policy->next_freq = UINT_MAX;
		return true;
	}

	if (h_policy->work_in_progress)
		return true;

	delta_ns = time - h_policy->last_freq_update_time;
	return delta_ns >= h_policy->min_rate_limit_ns;
}

static bool hor_up_down_rate_limit(struct hor_policy *h_policy, u64 time,
				   unsigned int next_freq)
{
	s64 delta_ns = time - h_policy->last_freq_update_time;

	if (h_policy->next_freq == UINT_MAX)
		return false;

	if (next_freq > h_policy->next_freq &&
	    delta_ns < h_policy->up_rate_delay_ns)
		return true;

	if (next_freq < h_policy->next_freq &&
	    delta_ns < h_policy->down_rate_delay_ns)
		return true;

	return false;
}

static void hor_update_commit(struct hor_policy *h_policy, u64 time,
			      unsigned int next_freq)
{
	struct cpufreq_policy *policy = h_policy->policy;

	if (h_policy->next_freq == next_freq)
		return;

	if (hor_up_down_rate_limit(h_policy, time, next_freq)) {
		h_policy->cached_raw_freq = h_policy->prev_cached_raw_freq;
		return;
	}

	h_policy->next_freq = next_freq;
	h_policy->last_freq_update_time = time;

	if (policy->fast_switch_enabled) {
		next_freq = cpufreq_driver_fast_switch(policy, next_freq);
		if (!next_freq)
			return;
		policy->cur = next_freq;
	} else {
		h_policy->work_in_progress = true;
		irq_work_queue(&h_policy->irq_work);
	}
}

static unsigned int hor_get_next_freq(struct hor_policy *h_policy, u64 time,
				      unsigned long util, unsigned long max)
{
	struct cpufreq_policy *policy = h_policy->policy;
	struct hor_tunables *tunables = h_policy->tunables;
	unsigned int base_freq = arch_scale_freq_invariant() ?
				 policy->cpuinfo.max_freq : policy->cur;
	unsigned int margin = READ_ONCE(tunables->util_margin);
	unsigned int eff_freq = READ_ONCE(tunables->efficient_freq);
	unsigned int hispeed_freq = READ_ONCE(tunables->hispeed_freq);
	unsigned int hispeed_load = READ_ONCE(tunables->hispeed_load);
	unsigned int freq;
	u64 raw;

	if (unlikely(!max))
		max = 1;

	raw = div64_u64((u64)base_freq * margin * util, (u64)max * 100ULL);
	freq = (raw > policy->cpuinfo.max_freq) ? policy->cpuinfo.max_freq :
						  (unsigned int)raw;

	if (hispeed_freq && hispeed_load &&
	    util * 100UL >= max * (unsigned long)hispeed_load &&
	    freq < hispeed_freq)
		freq = hispeed_freq;

	/* Hold short spikes at efficient_freq for up_delay before ramping high */
	if (eff_freq && h_policy->up_delay_ns > 0) {
		if (freq > eff_freq) {
			if (!h_policy->eff_plateau_start_time)
				h_policy->eff_plateau_start_time = time;
			if ((s64)(time - h_policy->eff_plateau_start_time) <
			    h_policy->up_delay_ns &&
			    util * 100UL < max * 95UL)
				freq = eff_freq;
		} else {
			h_policy->eff_plateau_start_time = 0;
		}
	}

	freq = clamp(freq, policy->min, policy->max);

	if (freq == h_policy->cached_raw_freq && h_policy->next_freq != UINT_MAX)
		return h_policy->next_freq;

	h_policy->prev_cached_raw_freq = h_policy->cached_raw_freq;
	h_policy->cached_raw_freq = freq;

	return cpufreq_driver_resolve_freq(policy, freq);
}

static void hor_get_util(unsigned long *util, unsigned long *max, int cpu)
{
	struct rq *rq = cpu_rq(cpu);
	struct hor_cpu *loadcpu = &per_cpu(hor_cpu, cpu);

	*max = arch_scale_cpu_capacity(NULL, cpu);
	*util = boosted_cpu_util(cpu, &loadcpu->walt_load);
#ifdef CONFIG_UCLAMP_TASK
	*util = uclamp_util_with(rq, *util, NULL);
#endif
}

static void hor_set_iowait_boost(struct hor_cpu *h_cpu, u64 time,
				 unsigned int flags)
{
	struct hor_policy *h_policy = h_cpu->h_policy;

	if (!READ_ONCE(h_policy->tunables->iowait_boost_enable))
		return;

	if (h_cpu->iowait_boost) {
		s64 delta_ns = time - h_cpu->last_update;

		if (delta_ns > TICK_NSEC) {
			h_cpu->iowait_boost = 0;
			h_cpu->iowait_boost_pending = false;
		}
	}

	if (flags & SCHED_CPUFREQ_IOWAIT) {
		if (h_cpu->iowait_boost_pending)
			return;

		h_cpu->iowait_boost_pending = true;
		if (h_cpu->iowait_boost) {
			h_cpu->iowait_boost <<= 1;
			if (h_cpu->iowait_boost > h_cpu->iowait_boost_max)
				h_cpu->iowait_boost = h_cpu->iowait_boost_max;
		} else {
			h_cpu->iowait_boost = h_policy->policy->min;
		}
	}
}

static void hor_iowait_boost(struct hor_cpu *h_cpu, unsigned long *util,
			     unsigned long *max)
{
	unsigned int boost_util, boost_max;

	if (!h_cpu->iowait_boost)
		return;

	if (h_cpu->iowait_boost_pending) {
		h_cpu->iowait_boost_pending = false;
	} else {
		h_cpu->iowait_boost >>= 1;
		if (h_cpu->iowait_boost < h_cpu->h_policy->policy->min) {
			h_cpu->iowait_boost = 0;
			return;
		}
	}

	boost_util = h_cpu->iowait_boost;
	boost_max = h_cpu->iowait_boost_max;

	if (*util * boost_max < *max * boost_util) {
		*util = boost_util;
		*max = boost_max;
	}
}

#ifdef CONFIG_NO_HZ_COMMON
static bool hor_cpu_is_busy(struct hor_cpu *h_cpu)
{
	unsigned long idle_calls = tick_nohz_get_idle_calls_cpu(h_cpu->cpu);
	bool ret = idle_calls == h_cpu->saved_idle_calls;

	h_cpu->saved_idle_calls = idle_calls;
	return ret;
}
#else
static inline bool hor_cpu_is_busy(struct hor_cpu *h_cpu) { return false; }
#endif

static void hor_update_single(struct update_util_data *hook, u64 time,
			      unsigned int flags)
{
	struct hor_cpu *h_cpu = container_of(hook, struct hor_cpu, update_util);
	struct hor_policy *h_policy = h_cpu->h_policy;
	unsigned long util, max;
	unsigned int next_f;
	bool busy;

	if (flags & SCHED_CPUFREQ_PL)
		return;

	hor_set_iowait_boost(h_cpu, time, flags);
	h_cpu->last_update = time;

	if (!hor_should_update_freq(h_policy, time))
		return;

	busy = hor_cpu_is_busy(h_cpu);
	hor_get_util(&util, &max, h_cpu->cpu);
	hor_iowait_boost(h_cpu, &util, &max);
	next_f = hor_get_next_freq(h_policy, time, util, max);

	if (busy && next_f < h_policy->next_freq &&
	    h_policy->next_freq != UINT_MAX) {
		next_f = h_policy->next_freq;
		h_policy->cached_raw_freq = h_policy->prev_cached_raw_freq;
	}

	hor_update_commit(h_policy, time, next_f);
}

static unsigned int hor_next_freq_shared(struct hor_cpu *h_cpu, u64 time)
{
	struct hor_policy *h_policy = h_cpu->h_policy;
	struct cpufreq_policy *policy = h_policy->policy;
	unsigned long util = 0, max = 1;
	unsigned int j;

	for_each_cpu(j, policy->cpus) {
		struct hor_cpu *j_cpu = &per_cpu(hor_cpu, j);
		unsigned long j_util, j_max;
		s64 delta_ns = time - j_cpu->last_update;

		if (delta_ns > hor_stale_ns) {
			j_cpu->iowait_boost = 0;
			j_cpu->iowait_boost_pending = false;
			continue;
		}

		j_util = j_cpu->util;
		j_max = j_cpu->max;
		if (j_util * max > j_max * util) {
			util = j_util;
			max = j_max;
		}

		hor_iowait_boost(j_cpu, &util, &max);
	}

	return hor_get_next_freq(h_policy, time, util, max);
}

static void hor_update_shared(struct update_util_data *hook, u64 time,
			      unsigned int flags)
{
	struct hor_cpu *h_cpu = container_of(hook, struct hor_cpu, update_util);
	struct hor_policy *h_policy = h_cpu->h_policy;
	unsigned long util, max;
	unsigned int next_f;

	if (flags & SCHED_CPUFREQ_PL)
		return;

	hor_get_util(&util, &max, h_cpu->cpu);

	raw_spin_lock(&h_policy->update_lock);

	h_cpu->util = util;
	h_cpu->max = max;
	h_cpu->flags = flags;

	hor_set_iowait_boost(h_cpu, time, flags);
	h_cpu->last_update = time;

	if (hor_should_update_freq(h_policy, time) &&
	    !(flags & SCHED_CPUFREQ_CONTINUE)) {
		next_f = hor_next_freq_shared(h_cpu, time);
		hor_update_commit(h_policy, time, next_f);
	}

	raw_spin_unlock(&h_policy->update_lock);
}

static void hor_work(struct kthread_work *work)
{
	struct hor_policy *h_policy = container_of(work, struct hor_policy, work);

	mutex_lock(&h_policy->work_lock);
	__cpufreq_driver_target(h_policy->policy, h_policy->next_freq,
				CPUFREQ_RELATION_L);
	mutex_unlock(&h_policy->work_lock);

	h_policy->work_in_progress = false;
}

static void hor_irq_work(struct irq_work *irq_work)
{
	struct hor_policy *h_policy =
		container_of(irq_work, struct hor_policy, irq_work);

	kthread_queue_work(&h_policy->worker, &h_policy->work);
}

/************************** sysfs interface ************************/

static ssize_t up_rate_limit_us_show(struct gov_attr_set *attr_set, char *buf)
{
	return sprintf(buf, "%u\n", to_hor_tunables(attr_set)->up_rate_limit_us);
}

static ssize_t up_rate_limit_us_store(struct gov_attr_set *attr_set,
				      const char *buf, size_t count)
{
	struct hor_tunables *tunables = to_hor_tunables(attr_set);
	struct hor_policy *h_policy;
	unsigned int val;

	if (kstrtouint(buf, 10, &val))
		return -EINVAL;

	tunables->up_rate_limit_us = val;
	list_for_each_entry(h_policy, &attr_set->policy_list, tunables_hook) {
		h_policy->up_rate_delay_ns = (s64)val * NSEC_PER_USEC;
		hor_update_min_rate_limit_ns(h_policy);
	}
	return count;
}

static ssize_t down_rate_limit_us_show(struct gov_attr_set *attr_set, char *buf)
{
	return sprintf(buf, "%u\n", to_hor_tunables(attr_set)->down_rate_limit_us);
}

static ssize_t down_rate_limit_us_store(struct gov_attr_set *attr_set,
					const char *buf, size_t count)
{
	struct hor_tunables *tunables = to_hor_tunables(attr_set);
	struct hor_policy *h_policy;
	unsigned int val;

	if (kstrtouint(buf, 10, &val))
		return -EINVAL;

	tunables->down_rate_limit_us = val;
	list_for_each_entry(h_policy, &attr_set->policy_list, tunables_hook) {
		h_policy->down_rate_delay_ns = (s64)val * NSEC_PER_USEC;
		hor_update_min_rate_limit_ns(h_policy);
	}
	return count;
}

static ssize_t efficient_freq_show(struct gov_attr_set *attr_set, char *buf)
{
	return sprintf(buf, "%u\n", to_hor_tunables(attr_set)->efficient_freq);
}

static ssize_t efficient_freq_store(struct gov_attr_set *attr_set,
				    const char *buf, size_t count)
{
	struct hor_tunables *tunables = to_hor_tunables(attr_set);
	unsigned int val;

	if (kstrtouint(buf, 10, &val))
		return -EINVAL;

	WRITE_ONCE(tunables->efficient_freq, val);
	return count;
}

static ssize_t up_delay_show(struct gov_attr_set *attr_set, char *buf)
{
	return sprintf(buf, "%u\n", to_hor_tunables(attr_set)->up_delay);
}

static ssize_t up_delay_store(struct gov_attr_set *attr_set,
			      const char *buf, size_t count)
{
	struct hor_tunables *tunables = to_hor_tunables(attr_set);
	struct hor_policy *h_policy;
	unsigned int val;

	if (kstrtouint(buf, 10, &val) || val > 500000)
		return -EINVAL;

	tunables->up_delay = val;
	list_for_each_entry(h_policy, &attr_set->policy_list, tunables_hook)
		h_policy->up_delay_ns = (s64)val * NSEC_PER_USEC;
	return count;
}

static ssize_t hispeed_freq_show(struct gov_attr_set *attr_set, char *buf)
{
	return sprintf(buf, "%u\n", to_hor_tunables(attr_set)->hispeed_freq);
}

static ssize_t hispeed_freq_store(struct gov_attr_set *attr_set,
				  const char *buf, size_t count)
{
	struct hor_tunables *tunables = to_hor_tunables(attr_set);
	unsigned int val;

	if (kstrtouint(buf, 10, &val))
		return -EINVAL;

	WRITE_ONCE(tunables->hispeed_freq, val);
	return count;
}

static ssize_t hispeed_load_show(struct gov_attr_set *attr_set, char *buf)
{
	return sprintf(buf, "%u\n", to_hor_tunables(attr_set)->hispeed_load);
}

static ssize_t hispeed_load_store(struct gov_attr_set *attr_set,
				  const char *buf, size_t count)
{
	struct hor_tunables *tunables = to_hor_tunables(attr_set);
	unsigned int val;

	if (kstrtouint(buf, 10, &val) || val > 100)
		return -EINVAL;

	WRITE_ONCE(tunables->hispeed_load, val);
	return count;
}

static ssize_t util_margin_show(struct gov_attr_set *attr_set, char *buf)
{
	return sprintf(buf, "%u\n", to_hor_tunables(attr_set)->util_margin);
}

static ssize_t util_margin_store(struct gov_attr_set *attr_set,
				 const char *buf, size_t count)
{
	struct hor_tunables *tunables = to_hor_tunables(attr_set);
	unsigned int val;

	if (kstrtouint(buf, 10, &val) || val < 100 || val > 200)
		return -EINVAL;

	WRITE_ONCE(tunables->util_margin, val);
	return count;
}

static ssize_t iowait_boost_enable_show(struct gov_attr_set *attr_set, char *buf)
{
	return sprintf(buf, "%u\n",
		       to_hor_tunables(attr_set)->iowait_boost_enable);
}

static ssize_t iowait_boost_enable_store(struct gov_attr_set *attr_set,
					 const char *buf, size_t count)
{
	struct hor_tunables *tunables = to_hor_tunables(attr_set);
	bool enable;

	if (kstrtobool(buf, &enable))
		return -EINVAL;

	WRITE_ONCE(tunables->iowait_boost_enable, enable);
	return count;
}

static struct governor_attr up_rate_limit_us = __ATTR_RW(up_rate_limit_us);
static struct governor_attr down_rate_limit_us = __ATTR_RW(down_rate_limit_us);
static struct governor_attr efficient_freq = __ATTR_RW(efficient_freq);
static struct governor_attr up_delay = __ATTR_RW(up_delay);
static struct governor_attr hispeed_freq = __ATTR_RW(hispeed_freq);
static struct governor_attr hispeed_load = __ATTR_RW(hispeed_load);
static struct governor_attr util_margin = __ATTR_RW(util_margin);
static struct governor_attr iowait_boost_enable = __ATTR_RW(iowait_boost_enable);

static struct attribute *hor_attributes[] = {
	&up_rate_limit_us.attr,
	&down_rate_limit_us.attr,
	&efficient_freq.attr,
	&up_delay.attr,
	&hispeed_freq.attr,
	&hispeed_load.attr,
	&util_margin.attr,
	&iowait_boost_enable.attr,
	NULL
};

static void hor_tunables_free(struct kobject *kobj)
{
	struct gov_attr_set *attr_set =
		container_of(kobj, struct gov_attr_set, kobj);

	kfree(to_hor_tunables(attr_set));
}

static struct kobj_type hor_tunables_ktype = {
	.default_attrs = hor_attributes,
	.sysfs_ops = &governor_sysfs_ops,
	.release = &hor_tunables_free,
};

/********************** cpufreq governor interface *********************/

static struct cpufreq_governor schedhorizon_gov;

static struct hor_policy *hor_policy_alloc(struct cpufreq_policy *policy)
{
	struct hor_policy *h_policy;

	h_policy = kzalloc(sizeof(*h_policy), GFP_KERNEL);
	if (!h_policy)
		return NULL;

	h_policy->policy = policy;
	raw_spin_lock_init(&h_policy->update_lock);
	return h_policy;
}

static int hor_kthread_create(struct hor_policy *h_policy)
{
	struct task_struct *thread;
	struct sched_param param = { .sched_priority = HOR_KTHREAD_PRIORITY };
	struct cpufreq_policy *policy = h_policy->policy;
	int ret;

	if (policy->fast_switch_enabled)
		return 0;

	kthread_init_work(&h_policy->work, hor_work);
	kthread_init_worker(&h_policy->worker);
	thread = kthread_create(kthread_worker_fn, &h_policy->worker,
				"horgov:%d",
				cpumask_first(policy->related_cpus));
	if (IS_ERR(thread))
		return PTR_ERR(thread);

	ret = sched_setscheduler_nocheck(thread, SCHED_FIFO, &param);
	if (ret) {
		kthread_stop(thread);
		return ret;
	}

	h_policy->thread = thread;
	if (!policy->dvfs_possible_from_any_cpu)
		kthread_bind_mask(thread, policy->related_cpus);

	init_irq_work(&h_policy->irq_work, hor_irq_work);
	mutex_init(&h_policy->work_lock);
	wake_up_process(thread);
	return 0;
}

static void hor_kthread_stop(struct hor_policy *h_policy)
{
	if (h_policy->policy->fast_switch_enabled)
		return;

	kthread_flush_worker(&h_policy->worker);
	kthread_stop(h_policy->thread);
	mutex_destroy(&h_policy->work_lock);
}

static struct hor_tunables *hor_tunables_alloc(struct hor_policy *h_policy)
{
	struct hor_tunables *tunables;

	tunables = kzalloc(sizeof(*tunables), GFP_KERNEL);
	if (tunables) {
		gov_attr_set_init(&tunables->attr_set, &h_policy->tunables_hook);
		if (!have_governor_per_policy())
			hor_global_tunables = tunables;
	}
	return tunables;
}

static void hor_tunables_save(struct cpufreq_policy *policy,
			      struct hor_tunables *tunables)
{
	int cpu;
	struct hor_tunables *cached = per_cpu(hor_cached_tunables, policy->cpu);

	if (!have_governor_per_policy())
		return;

	if (!cached) {
		cached = kzalloc(sizeof(*tunables), GFP_KERNEL);
		if (!cached)
			return;
		for_each_cpu(cpu, policy->related_cpus)
			per_cpu(hor_cached_tunables, cpu) = cached;
	}

	cached->up_rate_limit_us = tunables->up_rate_limit_us;
	cached->down_rate_limit_us = tunables->down_rate_limit_us;
	cached->efficient_freq = tunables->efficient_freq;
	cached->up_delay = tunables->up_delay;
	cached->hispeed_freq = tunables->hispeed_freq;
	cached->hispeed_load = tunables->hispeed_load;
	cached->util_margin = tunables->util_margin;
	cached->iowait_boost_enable = tunables->iowait_boost_enable;
}

static void hor_tunables_restore(struct cpufreq_policy *policy)
{
	struct hor_policy *h_policy = policy->governor_data;
	struct hor_tunables *tunables = h_policy->tunables;
	struct hor_tunables *cached = per_cpu(hor_cached_tunables, policy->cpu);

	if (!cached)
		return;

	tunables->up_rate_limit_us = cached->up_rate_limit_us;
	tunables->down_rate_limit_us = cached->down_rate_limit_us;
	tunables->efficient_freq = cached->efficient_freq;
	tunables->up_delay = cached->up_delay;
	tunables->hispeed_freq = cached->hispeed_freq;
	tunables->hispeed_load = cached->hispeed_load;
	tunables->util_margin = cached->util_margin;
	tunables->iowait_boost_enable = cached->iowait_boost_enable;
}

static int hor_init(struct cpufreq_policy *policy)
{
	struct hor_policy *h_policy;
	struct hor_tunables *tunables;
	unsigned int def_eff, def_hispeed;
	int ret = 0;

	if (policy->governor_data)
		return -EBUSY;

	cpufreq_enable_fast_switch(policy);

	h_policy = hor_policy_alloc(policy);
	if (!h_policy) {
		ret = -ENOMEM;
		goto disable_fast_switch;
	}

	ret = hor_kthread_create(h_policy);
	if (ret)
		goto free_h_policy;

	mutex_lock(&hor_global_tunables_lock);

	if (hor_global_tunables) {
		if (WARN_ON(have_governor_per_policy())) {
			ret = -EINVAL;
			goto stop_kthread;
		}
		policy->governor_data = h_policy;
		h_policy->tunables = hor_global_tunables;
		gov_attr_set_get(&hor_global_tunables->attr_set,
				 &h_policy->tunables_hook);
		goto out;
	}

	tunables = hor_tunables_alloc(h_policy);
	if (!tunables) {
		ret = -ENOMEM;
		goto stop_kthread;
	}

	def_eff = cpufreq_driver_resolve_freq(policy,
			(policy->cpuinfo.max_freq * 60) / 100);
	def_hispeed = cpufreq_driver_resolve_freq(policy,
			(policy->cpuinfo.max_freq * 75) / 100);
	tunables->up_rate_limit_us = HOR_DEFAULT_UP_RATE_US;
	tunables->down_rate_limit_us = HOR_DEFAULT_DOWN_RATE_US;
	tunables->efficient_freq = def_eff;
	tunables->up_delay = HOR_DEFAULT_UP_DELAY_US;
	tunables->hispeed_freq = def_hispeed;
	tunables->hispeed_load = HOR_DEFAULT_HISPEED_LOAD;
	tunables->util_margin = HOR_DEFAULT_UTIL_MARGIN;
	tunables->iowait_boost_enable = true;

	policy->governor_data = h_policy;
	h_policy->tunables = tunables;
	hor_stale_ns = sched_ravg_window + (sched_ravg_window >> 3);

	hor_tunables_restore(policy);

	ret = kobject_init_and_add(&tunables->attr_set.kobj,
				   &hor_tunables_ktype,
				   get_governor_parent_kobj(policy), "%s",
				   schedhorizon_gov.name);
	if (ret)
		goto fail;

out:
	mutex_unlock(&hor_global_tunables_lock);
	return 0;

fail:
	kobject_put(&tunables->attr_set.kobj);
	policy->governor_data = NULL;
	if (!have_governor_per_policy())
		hor_global_tunables = NULL;
stop_kthread:
	hor_kthread_stop(h_policy);
	mutex_unlock(&hor_global_tunables_lock);
free_h_policy:
	kfree(h_policy);
disable_fast_switch:
	cpufreq_disable_fast_switch(policy);
	pr_err("initialization failed (error %d)\n", ret);
	return ret;
}

static void hor_exit(struct cpufreq_policy *policy)
{
	struct hor_policy *h_policy = policy->governor_data;
	struct hor_tunables *tunables = h_policy->tunables;
	unsigned int count;

	mutex_lock(&hor_global_tunables_lock);
	count = gov_attr_set_put(&tunables->attr_set, &h_policy->tunables_hook);
	policy->governor_data = NULL;
	if (!count) {
		hor_tunables_save(policy, tunables);
		if (!have_governor_per_policy())
			hor_global_tunables = NULL;
	}
	mutex_unlock(&hor_global_tunables_lock);

	hor_kthread_stop(h_policy);
	kfree(h_policy);
	cpufreq_disable_fast_switch(policy);
}

static int hor_start(struct cpufreq_policy *policy)
{
	struct hor_policy *h_policy = policy->governor_data;
	unsigned int cpu;

	mutex_lock(&h_policy->tunables->attr_set.update_lock);
	h_policy->up_rate_delay_ns =
		(s64)h_policy->tunables->up_rate_limit_us * NSEC_PER_USEC;
	h_policy->down_rate_delay_ns =
		(s64)h_policy->tunables->down_rate_limit_us * NSEC_PER_USEC;
	h_policy->up_delay_ns =
		(s64)h_policy->tunables->up_delay * NSEC_PER_USEC;
	hor_update_min_rate_limit_ns(h_policy);
	mutex_unlock(&h_policy->tunables->attr_set.update_lock);

	h_policy->last_freq_update_time = 0;
	h_policy->eff_plateau_start_time = 0;
	h_policy->next_freq = UINT_MAX;
	h_policy->work_in_progress = false;
	h_policy->need_freq_update = false;
	h_policy->cached_raw_freq = 0;
	h_policy->prev_cached_raw_freq = 0;

	for_each_cpu(cpu, policy->cpus) {
		struct hor_cpu *h_cpu = &per_cpu(hor_cpu, cpu);

		memset(h_cpu, 0, sizeof(*h_cpu));
		h_cpu->cpu = cpu;
		h_cpu->h_policy = h_policy;
		h_cpu->iowait_boost_max = policy->cpuinfo.max_freq;
	}

	for_each_cpu(cpu, policy->cpus) {
		struct hor_cpu *h_cpu = &per_cpu(hor_cpu, cpu);

		cpufreq_add_update_util_hook(cpu, &h_cpu->update_util,
					     policy_is_shared(policy) ?
							hor_update_shared :
							hor_update_single);
	}
	return 0;
}

static void hor_stop(struct cpufreq_policy *policy)
{
	struct hor_policy *h_policy = policy->governor_data;
	unsigned int cpu;

	for_each_cpu(cpu, policy->cpus)
		cpufreq_remove_update_util_hook(cpu);

	synchronize_sched();

	if (!policy->fast_switch_enabled) {
		irq_work_sync(&h_policy->irq_work);
		kthread_cancel_work_sync(&h_policy->work);
	}
}

static void hor_limits(struct cpufreq_policy *policy)
{
	struct hor_policy *h_policy = policy->governor_data;
	unsigned long flags;
	unsigned int ret;
	int cpu;

	if (!policy->fast_switch_enabled) {
		mutex_lock(&h_policy->work_lock);
		cpufreq_policy_apply_limits(policy);
		mutex_unlock(&h_policy->work_lock);
	} else {
		raw_spin_lock_irqsave(&h_policy->update_lock, flags);
		ret = cpufreq_policy_apply_limits_fast(policy);
		if (ret && policy->cur != ret) {
			policy->cur = ret;
			for_each_cpu(cpu, policy->cpus)
				trace_cpu_frequency(ret, cpu);
		}
		raw_spin_unlock_irqrestore(&h_policy->update_lock, flags);
	}

	h_policy->need_freq_update = true;
}

static struct cpufreq_governor schedhorizon_gov = {
	.name = "schedhorizon",
	.owner = THIS_MODULE,
	.dynamic_switching = true,
	.init = hor_init,
	.exit = hor_exit,
	.start = hor_start,
	.stop = hor_stop,
	.limits = hor_limits,
};

static int __init hor_register(void)
{
	return cpufreq_register_governor(&schedhorizon_gov);
}
core_initcall(hor_register);
