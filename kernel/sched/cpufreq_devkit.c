// SPDX-License-Identifier: GPL-2.0
/*
 * CPUFreq 'devkit' governor — Scheduler-driven frequency scaling tuned for
 * compiling, scripting, container builds, and sustained multitasking.
 *
 * Uses exponential moving average (EMA) utilization smoothing, a thermally
 * sustainable cruising frequency (sustained_freq), and delayed turbo entry
 * (turbo_load + turbo_hold_us) to deliver high compile throughput without
 * premature thermal throttling.
 *
 * Exposes per-policy sysfs parameters:
 *   up_rate_limit_us, down_rate_limit_us, sustained_freq, sustained_load,
 *   turbo_load, turbo_hold_us, util_margin, ema_alpha, iowait_boost_enable
 */

#define pr_fmt(fmt) "cpufreq_devkit: " fmt

#include <linux/cpufreq.h>
#include <linux/kthread.h>
#include <linux/math64.h>
#include <linux/slab.h>
#include <linux/sched/sysctl.h>
#include <uapi/linux/sched/types.h>
#include <trace/events/power.h>
#include "sched.h"

#define DEV_KTHREAD_PRIORITY		50
#define DEV_DEFAULT_UP_RATE_US		1000
#define DEV_DEFAULT_DOWN_RATE_US	25000
#define DEV_DEFAULT_SUSTAINED_LOAD	70
#define DEV_DEFAULT_TURBO_LOAD		92
#define DEV_DEFAULT_TURBO_HOLD_US	15000
#define DEV_DEFAULT_UTIL_MARGIN		125
#define DEV_DEFAULT_EMA_ALPHA		65

struct dev_tunables {
	struct gov_attr_set attr_set;
	unsigned int up_rate_limit_us;
	unsigned int down_rate_limit_us;
	unsigned int sustained_freq;
	unsigned int sustained_load;
	unsigned int turbo_load;
	unsigned int turbo_hold_us;
	unsigned int util_margin;
	unsigned int ema_alpha;
	bool iowait_boost_enable;
};

struct dev_policy {
	struct cpufreq_policy *policy;
	struct dev_tunables *tunables;
	struct list_head tunables_hook;

	raw_spinlock_t update_lock;
	u64 last_freq_update_time;
	u64 turbo_start_time;
	s64 min_rate_limit_ns;
	s64 up_rate_delay_ns;
	s64 down_rate_delay_ns;
	s64 turbo_hold_ns;
	unsigned long smoothed_util;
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

struct dev_cpu {
	struct update_util_data update_util;
	struct dev_policy *d_policy;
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

static DEFINE_PER_CPU(struct dev_cpu, dev_cpu);
static unsigned int dev_stale_ns;
static DEFINE_PER_CPU(struct dev_tunables *, dev_cached_tunables);
static struct dev_tunables *dev_global_tunables;
static DEFINE_MUTEX(dev_global_tunables_lock);
static DEFINE_MUTEX(dev_min_rate_lock);

static inline struct dev_tunables *to_dev_tunables(struct gov_attr_set *attr_set)
{
	return container_of(attr_set, struct dev_tunables, attr_set);
}

static void dev_update_min_rate_limit_ns(struct dev_policy *d_policy)
{
	mutex_lock(&dev_min_rate_lock);
	d_policy->min_rate_limit_ns = min(d_policy->up_rate_delay_ns,
					  d_policy->down_rate_delay_ns);
	mutex_unlock(&dev_min_rate_lock);
}

static bool dev_should_update_freq(struct dev_policy *d_policy, u64 time)
{
	s64 delta_ns;

	if (d_policy->policy->fast_switch_enabled &&
	    !cpufreq_can_do_remote_dvfs(d_policy->policy))
		return false;

	if (unlikely(d_policy->need_freq_update)) {
		d_policy->need_freq_update = false;
		d_policy->next_freq = UINT_MAX;
		return true;
	}

	if (d_policy->work_in_progress)
		return true;

	delta_ns = time - d_policy->last_freq_update_time;
	return delta_ns >= d_policy->min_rate_limit_ns;
}

static bool dev_up_down_rate_limit(struct dev_policy *d_policy, u64 time,
				   unsigned int next_freq)
{
	s64 delta_ns = time - d_policy->last_freq_update_time;

	if (d_policy->next_freq == UINT_MAX)
		return false;

	if (next_freq > d_policy->next_freq &&
	    delta_ns < d_policy->up_rate_delay_ns)
		return true;

	if (next_freq < d_policy->next_freq &&
	    delta_ns < d_policy->down_rate_delay_ns)
		return true;

	return false;
}

static void dev_update_commit(struct dev_policy *d_policy, u64 time,
			      unsigned int next_freq)
{
	struct cpufreq_policy *policy = d_policy->policy;

	if (d_policy->next_freq == next_freq)
		return;

	if (dev_up_down_rate_limit(d_policy, time, next_freq)) {
		d_policy->cached_raw_freq = d_policy->prev_cached_raw_freq;
		return;
	}

	d_policy->next_freq = next_freq;
	d_policy->last_freq_update_time = time;

	if (policy->fast_switch_enabled) {
		next_freq = cpufreq_driver_fast_switch(policy, next_freq);
		if (!next_freq)
			return;
		policy->cur = next_freq;
	} else {
		d_policy->work_in_progress = true;
		irq_work_queue(&d_policy->irq_work);
	}
}

static unsigned int dev_get_next_freq(struct dev_policy *d_policy, u64 time,
				      unsigned long util, unsigned long max)
{
	struct cpufreq_policy *policy = d_policy->policy;
	struct dev_tunables *tunables = d_policy->tunables;
	unsigned int base_freq = arch_scale_freq_invariant() ?
				 policy->cpuinfo.max_freq : policy->cur;
	unsigned int margin = READ_ONCE(tunables->util_margin);
	unsigned int alpha = READ_ONCE(tunables->ema_alpha);
	unsigned int sustained_freq = READ_ONCE(tunables->sustained_freq);
	unsigned int sustained_load = READ_ONCE(tunables->sustained_load);
	unsigned int turbo_load = READ_ONCE(tunables->turbo_load);
	unsigned long eff_util, load_pct;
	unsigned int freq;
	u64 raw;

	if (unlikely(!max))
		max = 1;

	/* Smooth utilization with EMA to avoid voltage jitter during builds */
	if (d_policy->smoothed_util == 0 || alpha >= 100)
		eff_util = util;
	else
		eff_util = (util * alpha +
			    d_policy->smoothed_util * (100 - alpha)) / 100;
	d_policy->smoothed_util = eff_util;

	raw = div64_u64((u64)base_freq * margin * eff_util, (u64)max * 100ULL);
	freq = (raw > policy->cpuinfo.max_freq) ? policy->cpuinfo.max_freq :
						  (unsigned int)raw;

	load_pct = (eff_util * 100UL) / max;

	if (sustained_freq) {
		if (load_pct >= sustained_load && freq < sustained_freq)
			freq = sustained_freq;

		/* Gate turbo above sustained_freq until sustained high load */
		if (freq > sustained_freq) {
			if (load_pct < turbo_load) {
				d_policy->turbo_start_time = 0;
				freq = sustained_freq;
			} else if (d_policy->turbo_hold_ns > 0) {
				if (!d_policy->turbo_start_time)
					d_policy->turbo_start_time = time;
				if ((s64)(time - d_policy->turbo_start_time) <
				    d_policy->turbo_hold_ns)
					freq = sustained_freq;
			}
		} else {
			d_policy->turbo_start_time = 0;
		}
	}

	freq = clamp(freq, policy->min, policy->max);

	if (freq == d_policy->cached_raw_freq && d_policy->next_freq != UINT_MAX)
		return d_policy->next_freq;

	d_policy->prev_cached_raw_freq = d_policy->cached_raw_freq;
	d_policy->cached_raw_freq = freq;

	return cpufreq_driver_resolve_freq(policy, freq);
}

static void dev_get_util(unsigned long *util, unsigned long *max, int cpu)
{
	struct rq *rq = cpu_rq(cpu);
	struct dev_cpu *loadcpu = &per_cpu(dev_cpu, cpu);

	*max = arch_scale_cpu_capacity(NULL, cpu);
	*util = boosted_cpu_util(cpu, &loadcpu->walt_load);
#ifdef CONFIG_UCLAMP_TASK
	*util = uclamp_util_with(rq, *util, NULL);
#endif
}

static void dev_set_iowait_boost(struct dev_cpu *d_cpu, u64 time,
				 unsigned int flags)
{
	struct dev_policy *d_policy = d_cpu->d_policy;

	if (!READ_ONCE(d_policy->tunables->iowait_boost_enable))
		return;

	if (d_cpu->iowait_boost) {
		s64 delta_ns = time - d_cpu->last_update;

		if (delta_ns > TICK_NSEC) {
			d_cpu->iowait_boost = 0;
			d_cpu->iowait_boost_pending = false;
		}
	}

	if (flags & SCHED_CPUFREQ_IOWAIT) {
		if (d_cpu->iowait_boost_pending)
			return;

		d_cpu->iowait_boost_pending = true;
		if (d_cpu->iowait_boost) {
			d_cpu->iowait_boost <<= 1;
			if (d_cpu->iowait_boost > d_cpu->iowait_boost_max)
				d_cpu->iowait_boost = d_cpu->iowait_boost_max;
		} else {
			d_cpu->iowait_boost = d_policy->policy->min;
		}
	}
}

static void dev_iowait_boost(struct dev_cpu *d_cpu, unsigned long *util,
			     unsigned long *max)
{
	unsigned int boost_util, boost_max;

	if (!d_cpu->iowait_boost)
		return;

	if (d_cpu->iowait_boost_pending) {
		d_cpu->iowait_boost_pending = false;
	} else {
		d_cpu->iowait_boost >>= 1;
		if (d_cpu->iowait_boost < d_cpu->d_policy->policy->min) {
			d_cpu->iowait_boost = 0;
			return;
		}
	}

	boost_util = d_cpu->iowait_boost;
	boost_max = d_cpu->iowait_boost_max;

	if (*util * boost_max < *max * boost_util) {
		*util = boost_util;
		*max = boost_max;
	}
}

#ifdef CONFIG_NO_HZ_COMMON
static bool dev_cpu_is_busy(struct dev_cpu *d_cpu)
{
	unsigned long idle_calls = tick_nohz_get_idle_calls_cpu(d_cpu->cpu);
	bool ret = idle_calls == d_cpu->saved_idle_calls;

	d_cpu->saved_idle_calls = idle_calls;
	return ret;
}
#else
static inline bool dev_cpu_is_busy(struct dev_cpu *d_cpu) { return false; }
#endif

static void dev_update_single(struct update_util_data *hook, u64 time,
			      unsigned int flags)
{
	struct dev_cpu *d_cpu = container_of(hook, struct dev_cpu, update_util);
	struct dev_policy *d_policy = d_cpu->d_policy;
	unsigned long util, max;
	unsigned int next_f;
	bool busy;

	if (flags & SCHED_CPUFREQ_PL)
		return;

	dev_set_iowait_boost(d_cpu, time, flags);
	d_cpu->last_update = time;

	if (!dev_should_update_freq(d_policy, time))
		return;

	busy = dev_cpu_is_busy(d_cpu);
	dev_get_util(&util, &max, d_cpu->cpu);
	dev_iowait_boost(d_cpu, &util, &max);
	next_f = dev_get_next_freq(d_policy, time, util, max);

	if (busy && next_f < d_policy->next_freq &&
	    d_policy->next_freq != UINT_MAX) {
		next_f = d_policy->next_freq;
		d_policy->cached_raw_freq = d_policy->prev_cached_raw_freq;
	}

	dev_update_commit(d_policy, time, next_f);
}

static unsigned int dev_next_freq_shared(struct dev_cpu *d_cpu, u64 time)
{
	struct dev_policy *d_policy = d_cpu->d_policy;
	struct cpufreq_policy *policy = d_policy->policy;
	unsigned long util = 0, max = 1;
	unsigned int j;

	for_each_cpu(j, policy->cpus) {
		struct dev_cpu *j_cpu = &per_cpu(dev_cpu, j);
		unsigned long j_util, j_max;
		s64 delta_ns = time - j_cpu->last_update;

		if (delta_ns > dev_stale_ns) {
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

		dev_iowait_boost(j_cpu, &util, &max);
	}

	return dev_get_next_freq(d_policy, time, util, max);
}

static void dev_update_shared(struct update_util_data *hook, u64 time,
			      unsigned int flags)
{
	struct dev_cpu *d_cpu = container_of(hook, struct dev_cpu, update_util);
	struct dev_policy *d_policy = d_cpu->d_policy;
	unsigned long util, max;
	unsigned int next_f;

	if (flags & SCHED_CPUFREQ_PL)
		return;

	dev_get_util(&util, &max, d_cpu->cpu);

	raw_spin_lock(&d_policy->update_lock);

	d_cpu->util = util;
	d_cpu->max = max;
	d_cpu->flags = flags;

	dev_set_iowait_boost(d_cpu, time, flags);
	d_cpu->last_update = time;

	if (dev_should_update_freq(d_policy, time) &&
	    !(flags & SCHED_CPUFREQ_CONTINUE)) {
		next_f = dev_next_freq_shared(d_cpu, time);
		dev_update_commit(d_policy, time, next_f);
	}

	raw_spin_unlock(&d_policy->update_lock);
}

static void dev_work(struct kthread_work *work)
{
	struct dev_policy *d_policy = container_of(work, struct dev_policy, work);

	mutex_lock(&d_policy->work_lock);
	__cpufreq_driver_target(d_policy->policy, d_policy->next_freq,
				CPUFREQ_RELATION_L);
	mutex_unlock(&d_policy->work_lock);

	d_policy->work_in_progress = false;
}

static void dev_irq_work(struct irq_work *irq_work)
{
	struct dev_policy *d_policy =
		container_of(irq_work, struct dev_policy, irq_work);

	kthread_queue_work(&d_policy->worker, &d_policy->work);
}

/************************** sysfs interface ************************/

static ssize_t up_rate_limit_us_show(struct gov_attr_set *attr_set, char *buf)
{
	return sprintf(buf, "%u\n", to_dev_tunables(attr_set)->up_rate_limit_us);
}

static ssize_t up_rate_limit_us_store(struct gov_attr_set *attr_set,
				      const char *buf, size_t count)
{
	struct dev_tunables *tunables = to_dev_tunables(attr_set);
	struct dev_policy *d_policy;
	unsigned int val;

	if (kstrtouint(buf, 10, &val))
		return -EINVAL;

	tunables->up_rate_limit_us = val;
	list_for_each_entry(d_policy, &attr_set->policy_list, tunables_hook) {
		d_policy->up_rate_delay_ns = (s64)val * NSEC_PER_USEC;
		dev_update_min_rate_limit_ns(d_policy);
	}
	return count;
}

static ssize_t down_rate_limit_us_show(struct gov_attr_set *attr_set, char *buf)
{
	return sprintf(buf, "%u\n", to_dev_tunables(attr_set)->down_rate_limit_us);
}

static ssize_t down_rate_limit_us_store(struct gov_attr_set *attr_set,
					const char *buf, size_t count)
{
	struct dev_tunables *tunables = to_dev_tunables(attr_set);
	struct dev_policy *d_policy;
	unsigned int val;

	if (kstrtouint(buf, 10, &val))
		return -EINVAL;

	tunables->down_rate_limit_us = val;
	list_for_each_entry(d_policy, &attr_set->policy_list, tunables_hook) {
		d_policy->down_rate_delay_ns = (s64)val * NSEC_PER_USEC;
		dev_update_min_rate_limit_ns(d_policy);
	}
	return count;
}

static ssize_t sustained_freq_show(struct gov_attr_set *attr_set, char *buf)
{
	return sprintf(buf, "%u\n", to_dev_tunables(attr_set)->sustained_freq);
}

static ssize_t sustained_freq_store(struct gov_attr_set *attr_set,
				    const char *buf, size_t count)
{
	struct dev_tunables *tunables = to_dev_tunables(attr_set);
	unsigned int val;

	if (kstrtouint(buf, 10, &val))
		return -EINVAL;

	WRITE_ONCE(tunables->sustained_freq, val);
	return count;
}

static ssize_t sustained_load_show(struct gov_attr_set *attr_set, char *buf)
{
	return sprintf(buf, "%u\n", to_dev_tunables(attr_set)->sustained_load);
}

static ssize_t sustained_load_store(struct gov_attr_set *attr_set,
				    const char *buf, size_t count)
{
	struct dev_tunables *tunables = to_dev_tunables(attr_set);
	unsigned int val;

	if (kstrtouint(buf, 10, &val) || val > 100)
		return -EINVAL;

	WRITE_ONCE(tunables->sustained_load, val);
	return count;
}

static ssize_t turbo_load_show(struct gov_attr_set *attr_set, char *buf)
{
	return sprintf(buf, "%u\n", to_dev_tunables(attr_set)->turbo_load);
}

static ssize_t turbo_load_store(struct gov_attr_set *attr_set,
				const char *buf, size_t count)
{
	struct dev_tunables *tunables = to_dev_tunables(attr_set);
	unsigned int val;

	if (kstrtouint(buf, 10, &val) || val > 100)
		return -EINVAL;

	WRITE_ONCE(tunables->turbo_load, val);
	return count;
}

static ssize_t turbo_hold_us_show(struct gov_attr_set *attr_set, char *buf)
{
	return sprintf(buf, "%u\n", to_dev_tunables(attr_set)->turbo_hold_us);
}

static ssize_t turbo_hold_us_store(struct gov_attr_set *attr_set,
				   const char *buf, size_t count)
{
	struct dev_tunables *tunables = to_dev_tunables(attr_set);
	struct dev_policy *d_policy;
	unsigned int val;

	if (kstrtouint(buf, 10, &val) || val > 500000)
		return -EINVAL;

	tunables->turbo_hold_us = val;
	list_for_each_entry(d_policy, &attr_set->policy_list, tunables_hook)
		d_policy->turbo_hold_ns = (s64)val * NSEC_PER_USEC;
	return count;
}

static ssize_t util_margin_show(struct gov_attr_set *attr_set, char *buf)
{
	return sprintf(buf, "%u\n", to_dev_tunables(attr_set)->util_margin);
}

static ssize_t util_margin_store(struct gov_attr_set *attr_set,
				 const char *buf, size_t count)
{
	struct dev_tunables *tunables = to_dev_tunables(attr_set);
	unsigned int val;

	if (kstrtouint(buf, 10, &val) || val < 100 || val > 200)
		return -EINVAL;

	WRITE_ONCE(tunables->util_margin, val);
	return count;
}

static ssize_t ema_alpha_show(struct gov_attr_set *attr_set, char *buf)
{
	return sprintf(buf, "%u\n", to_dev_tunables(attr_set)->ema_alpha);
}

static ssize_t ema_alpha_store(struct gov_attr_set *attr_set,
			       const char *buf, size_t count)
{
	struct dev_tunables *tunables = to_dev_tunables(attr_set);
	unsigned int val;

	if (kstrtouint(buf, 10, &val) || val < 10 || val > 100)
		return -EINVAL;

	WRITE_ONCE(tunables->ema_alpha, val);
	return count;
}

static ssize_t iowait_boost_enable_show(struct gov_attr_set *attr_set, char *buf)
{
	return sprintf(buf, "%u\n",
		       to_dev_tunables(attr_set)->iowait_boost_enable);
}

static ssize_t iowait_boost_enable_store(struct gov_attr_set *attr_set,
					 const char *buf, size_t count)
{
	struct dev_tunables *tunables = to_dev_tunables(attr_set);
	bool enable;

	if (kstrtobool(buf, &enable))
		return -EINVAL;

	WRITE_ONCE(tunables->iowait_boost_enable, enable);
	return count;
}

static struct governor_attr up_rate_limit_us = __ATTR_RW(up_rate_limit_us);
static struct governor_attr down_rate_limit_us = __ATTR_RW(down_rate_limit_us);
static struct governor_attr sustained_freq = __ATTR_RW(sustained_freq);
static struct governor_attr sustained_load = __ATTR_RW(sustained_load);
static struct governor_attr turbo_load = __ATTR_RW(turbo_load);
static struct governor_attr turbo_hold_us = __ATTR_RW(turbo_hold_us);
static struct governor_attr util_margin = __ATTR_RW(util_margin);
static struct governor_attr ema_alpha = __ATTR_RW(ema_alpha);
static struct governor_attr iowait_boost_enable = __ATTR_RW(iowait_boost_enable);

static struct attribute *dev_attributes[] = {
	&up_rate_limit_us.attr,
	&down_rate_limit_us.attr,
	&sustained_freq.attr,
	&sustained_load.attr,
	&turbo_load.attr,
	&turbo_hold_us.attr,
	&util_margin.attr,
	&ema_alpha.attr,
	&iowait_boost_enable.attr,
	NULL
};

static void dev_tunables_free(struct kobject *kobj)
{
	struct gov_attr_set *attr_set =
		container_of(kobj, struct gov_attr_set, kobj);

	kfree(to_dev_tunables(attr_set));
}

static struct kobj_type dev_tunables_ktype = {
	.default_attrs = dev_attributes,
	.sysfs_ops = &governor_sysfs_ops,
	.release = &dev_tunables_free,
};

/********************** cpufreq governor interface *********************/

static struct cpufreq_governor devkit_gov;

static struct dev_policy *dev_policy_alloc(struct cpufreq_policy *policy)
{
	struct dev_policy *d_policy;

	d_policy = kzalloc(sizeof(*d_policy), GFP_KERNEL);
	if (!d_policy)
		return NULL;

	d_policy->policy = policy;
	raw_spin_lock_init(&d_policy->update_lock);
	return d_policy;
}

static int dev_kthread_create(struct dev_policy *d_policy)
{
	struct task_struct *thread;
	struct sched_param param = { .sched_priority = DEV_KTHREAD_PRIORITY };
	struct cpufreq_policy *policy = d_policy->policy;
	int ret;

	if (policy->fast_switch_enabled)
		return 0;

	kthread_init_work(&d_policy->work, dev_work);
	kthread_init_worker(&d_policy->worker);
	thread = kthread_create(kthread_worker_fn, &d_policy->worker,
				"devgov:%d",
				cpumask_first(policy->related_cpus));
	if (IS_ERR(thread))
		return PTR_ERR(thread);

	ret = sched_setscheduler_nocheck(thread, SCHED_FIFO, &param);
	if (ret) {
		kthread_stop(thread);
		return ret;
	}

	d_policy->thread = thread;
	if (!policy->dvfs_possible_from_any_cpu)
		kthread_bind_mask(thread, policy->related_cpus);

	init_irq_work(&d_policy->irq_work, dev_irq_work);
	mutex_init(&d_policy->work_lock);
	wake_up_process(thread);
	return 0;
}

static void dev_kthread_stop(struct dev_policy *d_policy)
{
	if (d_policy->policy->fast_switch_enabled)
		return;

	kthread_flush_worker(&d_policy->worker);
	kthread_stop(d_policy->thread);
	mutex_destroy(&d_policy->work_lock);
}

static struct dev_tunables *dev_tunables_alloc(struct dev_policy *d_policy)
{
	struct dev_tunables *tunables;

	tunables = kzalloc(sizeof(*tunables), GFP_KERNEL);
	if (tunables) {
		gov_attr_set_init(&tunables->attr_set, &d_policy->tunables_hook);
		if (!have_governor_per_policy())
			dev_global_tunables = tunables;
	}
	return tunables;
}

static void dev_tunables_save(struct cpufreq_policy *policy,
			      struct dev_tunables *tunables)
{
	int cpu;
	struct dev_tunables *cached = per_cpu(dev_cached_tunables, policy->cpu);

	if (!have_governor_per_policy())
		return;

	if (!cached) {
		cached = kzalloc(sizeof(*tunables), GFP_KERNEL);
		if (!cached)
			return;
		for_each_cpu(cpu, policy->related_cpus)
			per_cpu(dev_cached_tunables, cpu) = cached;
	}

	cached->up_rate_limit_us = tunables->up_rate_limit_us;
	cached->down_rate_limit_us = tunables->down_rate_limit_us;
	cached->sustained_freq = tunables->sustained_freq;
	cached->sustained_load = tunables->sustained_load;
	cached->turbo_load = tunables->turbo_load;
	cached->turbo_hold_us = tunables->turbo_hold_us;
	cached->util_margin = tunables->util_margin;
	cached->ema_alpha = tunables->ema_alpha;
	cached->iowait_boost_enable = tunables->iowait_boost_enable;
}

static void dev_tunables_restore(struct cpufreq_policy *policy)
{
	struct dev_policy *d_policy = policy->governor_data;
	struct dev_tunables *tunables = d_policy->tunables;
	struct dev_tunables *cached = per_cpu(dev_cached_tunables, policy->cpu);

	if (!cached)
		return;

	tunables->up_rate_limit_us = cached->up_rate_limit_us;
	tunables->down_rate_limit_us = cached->down_rate_limit_us;
	tunables->sustained_freq = cached->sustained_freq;
	tunables->sustained_load = cached->sustained_load;
	tunables->turbo_load = cached->turbo_load;
	tunables->turbo_hold_us = cached->turbo_hold_us;
	tunables->util_margin = cached->util_margin;
	tunables->ema_alpha = cached->ema_alpha;
	tunables->iowait_boost_enable = cached->iowait_boost_enable;
}

static int dev_init(struct cpufreq_policy *policy)
{
	struct dev_policy *d_policy;
	struct dev_tunables *tunables;
	unsigned int def_sustained;
	int ret = 0;

	if (policy->governor_data)
		return -EBUSY;

	cpufreq_enable_fast_switch(policy);

	d_policy = dev_policy_alloc(policy);
	if (!d_policy) {
		ret = -ENOMEM;
		goto disable_fast_switch;
	}

	ret = dev_kthread_create(d_policy);
	if (ret)
		goto free_d_policy;

	mutex_lock(&dev_global_tunables_lock);

	if (dev_global_tunables) {
		if (WARN_ON(have_governor_per_policy())) {
			ret = -EINVAL;
			goto stop_kthread;
		}
		policy->governor_data = d_policy;
		d_policy->tunables = dev_global_tunables;
		gov_attr_set_get(&dev_global_tunables->attr_set,
				 &d_policy->tunables_hook);
		goto out;
	}

	tunables = dev_tunables_alloc(d_policy);
	if (!tunables) {
		ret = -ENOMEM;
		goto stop_kthread;
	}

	def_sustained = cpufreq_driver_resolve_freq(policy,
			(policy->cpuinfo.max_freq * 75) / 100);
	tunables->up_rate_limit_us = DEV_DEFAULT_UP_RATE_US;
	tunables->down_rate_limit_us = DEV_DEFAULT_DOWN_RATE_US;
	tunables->sustained_freq = def_sustained;
	tunables->sustained_load = DEV_DEFAULT_SUSTAINED_LOAD;
	tunables->turbo_load = DEV_DEFAULT_TURBO_LOAD;
	tunables->turbo_hold_us = DEV_DEFAULT_TURBO_HOLD_US;
	tunables->util_margin = DEV_DEFAULT_UTIL_MARGIN;
	tunables->ema_alpha = DEV_DEFAULT_EMA_ALPHA;
	tunables->iowait_boost_enable = true;

	policy->governor_data = d_policy;
	d_policy->tunables = tunables;
	dev_stale_ns = sched_ravg_window + (sched_ravg_window >> 3);

	dev_tunables_restore(policy);

	ret = kobject_init_and_add(&tunables->attr_set.kobj,
				   &dev_tunables_ktype,
				   get_governor_parent_kobj(policy), "%s",
				   devkit_gov.name);
	if (ret)
		goto fail;

out:
	mutex_unlock(&dev_global_tunables_lock);
	return 0;

fail:
	kobject_put(&tunables->attr_set.kobj);
	policy->governor_data = NULL;
	if (!have_governor_per_policy())
		dev_global_tunables = NULL;
stop_kthread:
	dev_kthread_stop(d_policy);
	mutex_unlock(&dev_global_tunables_lock);
free_d_policy:
	kfree(d_policy);
disable_fast_switch:
	cpufreq_disable_fast_switch(policy);
	pr_err("initialization failed (error %d)\n", ret);
	return ret;
}

static void dev_exit(struct cpufreq_policy *policy)
{
	struct dev_policy *d_policy = policy->governor_data;
	struct dev_tunables *tunables = d_policy->tunables;
	unsigned int count;

	mutex_lock(&dev_global_tunables_lock);
	count = gov_attr_set_put(&tunables->attr_set, &d_policy->tunables_hook);
	policy->governor_data = NULL;
	if (!count) {
		dev_tunables_save(policy, tunables);
		if (!have_governor_per_policy())
			dev_global_tunables = NULL;
	}
	mutex_unlock(&dev_global_tunables_lock);

	dev_kthread_stop(d_policy);
	kfree(d_policy);
	cpufreq_disable_fast_switch(policy);
}

static int dev_start(struct cpufreq_policy *policy)
{
	struct dev_policy *d_policy = policy->governor_data;
	unsigned int cpu;

	mutex_lock(&d_policy->tunables->attr_set.update_lock);
	d_policy->up_rate_delay_ns =
		(s64)d_policy->tunables->up_rate_limit_us * NSEC_PER_USEC;
	d_policy->down_rate_delay_ns =
		(s64)d_policy->tunables->down_rate_limit_us * NSEC_PER_USEC;
	d_policy->turbo_hold_ns =
		(s64)d_policy->tunables->turbo_hold_us * NSEC_PER_USEC;
	dev_update_min_rate_limit_ns(d_policy);
	mutex_unlock(&d_policy->tunables->attr_set.update_lock);

	d_policy->last_freq_update_time = 0;
	d_policy->turbo_start_time = 0;
	d_policy->smoothed_util = 0;
	d_policy->next_freq = UINT_MAX;
	d_policy->work_in_progress = false;
	d_policy->need_freq_update = false;
	d_policy->cached_raw_freq = 0;
	d_policy->prev_cached_raw_freq = 0;

	for_each_cpu(cpu, policy->cpus) {
		struct dev_cpu *d_cpu = &per_cpu(dev_cpu, cpu);

		memset(d_cpu, 0, sizeof(*d_cpu));
		d_cpu->cpu = cpu;
		d_cpu->d_policy = d_policy;
		d_cpu->iowait_boost_max = policy->cpuinfo.max_freq;
	}

	for_each_cpu(cpu, policy->cpus) {
		struct dev_cpu *d_cpu = &per_cpu(dev_cpu, cpu);

		cpufreq_add_update_util_hook(cpu, &d_cpu->update_util,
					     policy_is_shared(policy) ?
							dev_update_shared :
							dev_update_single);
	}
	return 0;
}

static void dev_stop(struct cpufreq_policy *policy)
{
	struct dev_policy *d_policy = policy->governor_data;
	unsigned int cpu;

	for_each_cpu(cpu, policy->cpus)
		cpufreq_remove_update_util_hook(cpu);

	synchronize_sched();

	if (!policy->fast_switch_enabled) {
		irq_work_sync(&d_policy->irq_work);
		kthread_cancel_work_sync(&d_policy->work);
	}
}

static void dev_limits(struct cpufreq_policy *policy)
{
	struct dev_policy *d_policy = policy->governor_data;
	unsigned long flags;
	unsigned int ret;
	int cpu;

	if (!policy->fast_switch_enabled) {
		mutex_lock(&d_policy->work_lock);
		cpufreq_policy_apply_limits(policy);
		mutex_unlock(&d_policy->work_lock);
	} else {
		raw_spin_lock_irqsave(&d_policy->update_lock, flags);
		ret = cpufreq_policy_apply_limits_fast(policy);
		if (ret && policy->cur != ret) {
			policy->cur = ret;
			for_each_cpu(cpu, policy->cpus)
				trace_cpu_frequency(ret, cpu);
		}
		raw_spin_unlock_irqrestore(&d_policy->update_lock, flags);
	}

	d_policy->need_freq_update = true;
}

static struct cpufreq_governor devkit_gov = {
	.name = "devkit",
	.owner = THIS_MODULE,
	.dynamic_switching = true,
	.init = dev_init,
	.exit = dev_exit,
	.start = dev_start,
	.stop = dev_stop,
	.limits = dev_limits,
};

static int __init dev_register(void)
{
	return cpufreq_register_governor(&devkit_gov);
}
core_initcall(dev_register);
