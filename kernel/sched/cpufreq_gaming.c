// SPDX-License-Identifier: GPL-2.0
/*
 * CPUFreq 'gaming' governor — Scheduler-driven, low-latency, frame-stable
 * frequency scaling tuned for gaming workloads on heterogeneous SoCs.
 *
 * Exposes per-policy sysfs parameters:
 *   up_rate_limit_us, down_rate_limit_us, hispeed_freq, hispeed_load,
 *   floor_freq, util_margin, frame_hold_us, iowait_boost_enable, boost
 */

#define pr_fmt(fmt) "cpufreq_gaming: " fmt

#include <linux/cpufreq.h>
#include <linux/kthread.h>
#include <linux/math64.h>
#include <linux/slab.h>
#include <linux/sched/sysctl.h>
#include <uapi/linux/sched/types.h>
#include <trace/events/power.h>
#include "sched.h"

#define GAM_KTHREAD_PRIORITY		50
#define GAM_DEFAULT_UP_RATE_US		250
#define GAM_DEFAULT_DOWN_RATE_US	40000
#define GAM_DEFAULT_HISPEED_LOAD	65
#define GAM_DEFAULT_UTIL_MARGIN		135
#define GAM_DEFAULT_FRAME_HOLD_US	33000

struct gam_tunables {
	struct gov_attr_set attr_set;
	unsigned int up_rate_limit_us;
	unsigned int down_rate_limit_us;
	unsigned int hispeed_freq;
	unsigned int hispeed_load;
	unsigned int floor_freq;
	unsigned int util_margin;
	unsigned int frame_hold_us;
	bool iowait_boost_enable;
	bool boost;
};

struct gam_policy {
	struct cpufreq_policy *policy;
	struct gam_tunables *tunables;
	struct list_head tunables_hook;

	raw_spinlock_t update_lock;
	u64 last_freq_update_time;
	u64 last_high_freq_time;
	s64 min_rate_limit_ns;
	s64 up_rate_delay_ns;
	s64 down_rate_delay_ns;
	s64 frame_hold_ns;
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

struct gam_cpu {
	struct update_util_data update_util;
	struct gam_policy *g_policy;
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

static DEFINE_PER_CPU(struct gam_cpu, gam_cpu);
static unsigned int gam_stale_ns;
static DEFINE_PER_CPU(struct gam_tunables *, gam_cached_tunables);
static struct gam_tunables *gam_global_tunables;
static DEFINE_MUTEX(gam_global_tunables_lock);
static DEFINE_MUTEX(gam_min_rate_lock);

static inline struct gam_tunables *to_gam_tunables(struct gov_attr_set *attr_set)
{
	return container_of(attr_set, struct gam_tunables, attr_set);
}

static void gam_update_min_rate_limit_ns(struct gam_policy *g_policy)
{
	mutex_lock(&gam_min_rate_lock);
	g_policy->min_rate_limit_ns = min(g_policy->up_rate_delay_ns,
					  g_policy->down_rate_delay_ns);
	mutex_unlock(&gam_min_rate_lock);
}

static bool gam_should_update_freq(struct gam_policy *g_policy, u64 time)
{
	s64 delta_ns;

	if (g_policy->policy->fast_switch_enabled &&
	    !cpufreq_can_do_remote_dvfs(g_policy->policy))
		return false;

	if (unlikely(g_policy->need_freq_update)) {
		g_policy->need_freq_update = false;
		g_policy->next_freq = UINT_MAX;
		return true;
	}

	if (g_policy->work_in_progress)
		return true;

	delta_ns = time - g_policy->last_freq_update_time;
	return delta_ns >= g_policy->min_rate_limit_ns;
}

static bool gam_up_down_rate_limit(struct gam_policy *g_policy, u64 time,
				   unsigned int next_freq)
{
	s64 delta_ns = time - g_policy->last_freq_update_time;

	if (g_policy->next_freq == UINT_MAX)
		return false;

	if (next_freq > g_policy->next_freq &&
	    delta_ns < g_policy->up_rate_delay_ns)
		return true;

	if (next_freq < g_policy->next_freq) {
		if (delta_ns < g_policy->down_rate_delay_ns)
			return true;
		if (g_policy->frame_hold_ns > 0 &&
		    (s64)(time - g_policy->last_high_freq_time) <
		    g_policy->frame_hold_ns)
			return true;
	}

	return false;
}

static void gam_update_commit(struct gam_policy *g_policy, u64 time,
			      unsigned int next_freq)
{
	struct cpufreq_policy *policy = g_policy->policy;

	if (g_policy->next_freq == next_freq)
		return;

	if (gam_up_down_rate_limit(g_policy, time, next_freq)) {
		g_policy->cached_raw_freq = g_policy->prev_cached_raw_freq;
		return;
	}

	if (g_policy->next_freq == UINT_MAX || next_freq > g_policy->next_freq)
		g_policy->last_high_freq_time = time;

	g_policy->next_freq = next_freq;
	g_policy->last_freq_update_time = time;

	if (policy->fast_switch_enabled) {
		next_freq = cpufreq_driver_fast_switch(policy, next_freq);
		if (!next_freq)
			return;
		policy->cur = next_freq;
	} else {
		g_policy->work_in_progress = true;
		irq_work_queue(&g_policy->irq_work);
	}
}

static unsigned int gam_get_next_freq(struct gam_policy *g_policy,
				      unsigned long util, unsigned long max)
{
	struct cpufreq_policy *policy = g_policy->policy;
	struct gam_tunables *tunables = g_policy->tunables;
	unsigned int base_freq = arch_scale_freq_invariant() ?
				 policy->cpuinfo.max_freq : policy->cur;
	unsigned int margin = READ_ONCE(tunables->util_margin);
	unsigned int hispeed_freq = READ_ONCE(tunables->hispeed_freq);
	unsigned int hispeed_load = READ_ONCE(tunables->hispeed_load);
	unsigned int floor_freq = READ_ONCE(tunables->floor_freq);
	bool boost = READ_ONCE(tunables->boost);
	unsigned int freq;
	u64 raw;

	if (unlikely(boost)) {
		g_policy->cached_raw_freq = policy->max;
		return cpufreq_driver_resolve_freq(policy, policy->max);
	}

	if (unlikely(!max))
		max = 1;

	raw = div64_u64((u64)base_freq * margin * util, (u64)max * 100ULL);
	freq = (raw > policy->cpuinfo.max_freq) ? policy->cpuinfo.max_freq :
						  (unsigned int)raw;

	/* Jump immediately to hispeed_freq once load reaches hispeed_load */
	if (hispeed_freq && hispeed_load &&
	    util * 100UL >= max * (unsigned long)hispeed_load &&
	    freq < hispeed_freq)
		freq = hispeed_freq;

	/* Keep active floor_freq to prevent frame-time drops */
	if (floor_freq && freq < floor_freq)
		freq = floor_freq;

	freq = clamp(freq, policy->min, policy->max);

	if (freq == g_policy->cached_raw_freq && g_policy->next_freq != UINT_MAX)
		return g_policy->next_freq;

	g_policy->prev_cached_raw_freq = g_policy->cached_raw_freq;
	g_policy->cached_raw_freq = freq;

	return cpufreq_driver_resolve_freq(policy, freq);
}

static void gam_get_util(unsigned long *util, unsigned long *max, int cpu)
{
	struct rq *rq = cpu_rq(cpu);
	struct gam_cpu *loadcpu = &per_cpu(gam_cpu, cpu);

	*max = arch_scale_cpu_capacity(NULL, cpu);
	*util = boosted_cpu_util(cpu, &loadcpu->walt_load);
#ifdef CONFIG_UCLAMP_TASK
	*util = uclamp_util_with(rq, *util, NULL);
#endif
}

static void gam_set_iowait_boost(struct gam_cpu *g_cpu, u64 time,
				 unsigned int flags)
{
	struct gam_policy *g_policy = g_cpu->g_policy;

	if (!READ_ONCE(g_policy->tunables->iowait_boost_enable))
		return;

	if (g_cpu->iowait_boost) {
		s64 delta_ns = time - g_cpu->last_update;

		if (delta_ns > TICK_NSEC) {
			g_cpu->iowait_boost = 0;
			g_cpu->iowait_boost_pending = false;
		}
	}

	if (flags & SCHED_CPUFREQ_IOWAIT) {
		if (g_cpu->iowait_boost_pending)
			return;

		g_cpu->iowait_boost_pending = true;
		if (g_cpu->iowait_boost) {
			g_cpu->iowait_boost <<= 1;
			if (g_cpu->iowait_boost > g_cpu->iowait_boost_max)
				g_cpu->iowait_boost = g_cpu->iowait_boost_max;
		} else {
			g_cpu->iowait_boost = g_policy->policy->min;
		}
	}
}

static void gam_iowait_boost(struct gam_cpu *g_cpu, unsigned long *util,
			     unsigned long *max)
{
	unsigned int boost_util, boost_max;

	if (!g_cpu->iowait_boost)
		return;

	if (g_cpu->iowait_boost_pending) {
		g_cpu->iowait_boost_pending = false;
	} else {
		g_cpu->iowait_boost >>= 1;
		if (g_cpu->iowait_boost < g_cpu->g_policy->policy->min) {
			g_cpu->iowait_boost = 0;
			return;
		}
	}

	boost_util = g_cpu->iowait_boost;
	boost_max = g_cpu->iowait_boost_max;

	if (*util * boost_max < *max * boost_util) {
		*util = boost_util;
		*max = boost_max;
	}
}

#ifdef CONFIG_NO_HZ_COMMON
static bool gam_cpu_is_busy(struct gam_cpu *g_cpu)
{
	unsigned long idle_calls = tick_nohz_get_idle_calls_cpu(g_cpu->cpu);
	bool ret = idle_calls == g_cpu->saved_idle_calls;

	g_cpu->saved_idle_calls = idle_calls;
	return ret;
}
#else
static inline bool gam_cpu_is_busy(struct gam_cpu *g_cpu) { return false; }
#endif

static void gam_update_single(struct update_util_data *hook, u64 time,
			      unsigned int flags)
{
	struct gam_cpu *g_cpu = container_of(hook, struct gam_cpu, update_util);
	struct gam_policy *g_policy = g_cpu->g_policy;
	unsigned long util, max;
	unsigned int next_f;
	bool busy;

	if (flags & SCHED_CPUFREQ_PL)
		return;

	gam_set_iowait_boost(g_cpu, time, flags);
	g_cpu->last_update = time;

	if (!gam_should_update_freq(g_policy, time))
		return;

	busy = gam_cpu_is_busy(g_cpu);
	gam_get_util(&util, &max, g_cpu->cpu);
	gam_iowait_boost(g_cpu, &util, &max);
	next_f = gam_get_next_freq(g_policy, util, max);

	if (busy && next_f < g_policy->next_freq &&
	    g_policy->next_freq != UINT_MAX) {
		next_f = g_policy->next_freq;
		g_policy->cached_raw_freq = g_policy->prev_cached_raw_freq;
	}

	gam_update_commit(g_policy, time, next_f);
}

static unsigned int gam_next_freq_shared(struct gam_cpu *g_cpu, u64 time)
{
	struct gam_policy *g_policy = g_cpu->g_policy;
	struct cpufreq_policy *policy = g_policy->policy;
	unsigned long util = 0, max = 1;
	unsigned int j;

	for_each_cpu(j, policy->cpus) {
		struct gam_cpu *j_cpu = &per_cpu(gam_cpu, j);
		unsigned long j_util, j_max;
		s64 delta_ns = time - j_cpu->last_update;

		if (delta_ns > gam_stale_ns) {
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

		gam_iowait_boost(j_cpu, &util, &max);
	}

	return gam_get_next_freq(g_policy, util, max);
}

static void gam_update_shared(struct update_util_data *hook, u64 time,
			      unsigned int flags)
{
	struct gam_cpu *g_cpu = container_of(hook, struct gam_cpu, update_util);
	struct gam_policy *g_policy = g_cpu->g_policy;
	unsigned long util, max;
	unsigned int next_f;

	if (flags & SCHED_CPUFREQ_PL)
		return;

	gam_get_util(&util, &max, g_cpu->cpu);

	raw_spin_lock(&g_policy->update_lock);

	g_cpu->util = util;
	g_cpu->max = max;
	g_cpu->flags = flags;

	gam_set_iowait_boost(g_cpu, time, flags);
	g_cpu->last_update = time;

	if (gam_should_update_freq(g_policy, time) &&
	    !(flags & SCHED_CPUFREQ_CONTINUE)) {
		next_f = gam_next_freq_shared(g_cpu, time);
		gam_update_commit(g_policy, time, next_f);
	}

	raw_spin_unlock(&g_policy->update_lock);
}

static void gam_work(struct kthread_work *work)
{
	struct gam_policy *g_policy = container_of(work, struct gam_policy, work);

	mutex_lock(&g_policy->work_lock);
	__cpufreq_driver_target(g_policy->policy, g_policy->next_freq,
				CPUFREQ_RELATION_L);
	mutex_unlock(&g_policy->work_lock);

	g_policy->work_in_progress = false;
}

static void gam_irq_work(struct irq_work *irq_work)
{
	struct gam_policy *g_policy =
		container_of(irq_work, struct gam_policy, irq_work);

	kthread_queue_work(&g_policy->worker, &g_policy->work);
}

/************************** sysfs interface ************************/

static ssize_t up_rate_limit_us_show(struct gov_attr_set *attr_set, char *buf)
{
	return sprintf(buf, "%u\n", to_gam_tunables(attr_set)->up_rate_limit_us);
}

static ssize_t up_rate_limit_us_store(struct gov_attr_set *attr_set,
				      const char *buf, size_t count)
{
	struct gam_tunables *tunables = to_gam_tunables(attr_set);
	struct gam_policy *g_policy;
	unsigned int val;

	if (kstrtouint(buf, 10, &val))
		return -EINVAL;

	tunables->up_rate_limit_us = val;
	list_for_each_entry(g_policy, &attr_set->policy_list, tunables_hook) {
		g_policy->up_rate_delay_ns = (s64)val * NSEC_PER_USEC;
		gam_update_min_rate_limit_ns(g_policy);
	}
	return count;
}

static ssize_t down_rate_limit_us_show(struct gov_attr_set *attr_set, char *buf)
{
	return sprintf(buf, "%u\n", to_gam_tunables(attr_set)->down_rate_limit_us);
}

static ssize_t down_rate_limit_us_store(struct gov_attr_set *attr_set,
					const char *buf, size_t count)
{
	struct gam_tunables *tunables = to_gam_tunables(attr_set);
	struct gam_policy *g_policy;
	unsigned int val;

	if (kstrtouint(buf, 10, &val))
		return -EINVAL;

	tunables->down_rate_limit_us = val;
	list_for_each_entry(g_policy, &attr_set->policy_list, tunables_hook) {
		g_policy->down_rate_delay_ns = (s64)val * NSEC_PER_USEC;
		gam_update_min_rate_limit_ns(g_policy);
	}
	return count;
}

static ssize_t hispeed_freq_show(struct gov_attr_set *attr_set, char *buf)
{
	return sprintf(buf, "%u\n", to_gam_tunables(attr_set)->hispeed_freq);
}

static ssize_t hispeed_freq_store(struct gov_attr_set *attr_set,
				  const char *buf, size_t count)
{
	struct gam_tunables *tunables = to_gam_tunables(attr_set);
	unsigned int val;

	if (kstrtouint(buf, 10, &val))
		return -EINVAL;

	WRITE_ONCE(tunables->hispeed_freq, val);
	return count;
}

static ssize_t hispeed_load_show(struct gov_attr_set *attr_set, char *buf)
{
	return sprintf(buf, "%u\n", to_gam_tunables(attr_set)->hispeed_load);
}

static ssize_t hispeed_load_store(struct gov_attr_set *attr_set,
				  const char *buf, size_t count)
{
	struct gam_tunables *tunables = to_gam_tunables(attr_set);
	unsigned int val;

	if (kstrtouint(buf, 10, &val) || val > 100)
		return -EINVAL;

	WRITE_ONCE(tunables->hispeed_load, val);
	return count;
}

static ssize_t floor_freq_show(struct gov_attr_set *attr_set, char *buf)
{
	return sprintf(buf, "%u\n", to_gam_tunables(attr_set)->floor_freq);
}

static ssize_t floor_freq_store(struct gov_attr_set *attr_set,
				const char *buf, size_t count)
{
	struct gam_tunables *tunables = to_gam_tunables(attr_set);
	struct gam_policy *g_policy;
	unsigned int val;

	if (kstrtouint(buf, 10, &val))
		return -EINVAL;

	WRITE_ONCE(tunables->floor_freq, val);
	list_for_each_entry(g_policy, &attr_set->policy_list, tunables_hook)
		g_policy->need_freq_update = true;
	return count;
}

static ssize_t util_margin_show(struct gov_attr_set *attr_set, char *buf)
{
	return sprintf(buf, "%u\n", to_gam_tunables(attr_set)->util_margin);
}

static ssize_t util_margin_store(struct gov_attr_set *attr_set,
				 const char *buf, size_t count)
{
	struct gam_tunables *tunables = to_gam_tunables(attr_set);
	unsigned int val;

	if (kstrtouint(buf, 10, &val) || val < 100 || val > 200)
		return -EINVAL;

	WRITE_ONCE(tunables->util_margin, val);
	return count;
}

static ssize_t frame_hold_us_show(struct gov_attr_set *attr_set, char *buf)
{
	return sprintf(buf, "%u\n", to_gam_tunables(attr_set)->frame_hold_us);
}

static ssize_t frame_hold_us_store(struct gov_attr_set *attr_set,
				   const char *buf, size_t count)
{
	struct gam_tunables *tunables = to_gam_tunables(attr_set);
	struct gam_policy *g_policy;
	unsigned int val;

	if (kstrtouint(buf, 10, &val) || val > 500000)
		return -EINVAL;

	tunables->frame_hold_us = val;
	list_for_each_entry(g_policy, &attr_set->policy_list, tunables_hook)
		g_policy->frame_hold_ns = (s64)val * NSEC_PER_USEC;
	return count;
}

static ssize_t iowait_boost_enable_show(struct gov_attr_set *attr_set, char *buf)
{
	return sprintf(buf, "%u\n",
		       to_gam_tunables(attr_set)->iowait_boost_enable);
}

static ssize_t iowait_boost_enable_store(struct gov_attr_set *attr_set,
					 const char *buf, size_t count)
{
	struct gam_tunables *tunables = to_gam_tunables(attr_set);
	bool enable;

	if (kstrtobool(buf, &enable))
		return -EINVAL;

	WRITE_ONCE(tunables->iowait_boost_enable, enable);
	return count;
}

static ssize_t boost_show(struct gov_attr_set *attr_set, char *buf)
{
	return sprintf(buf, "%u\n", to_gam_tunables(attr_set)->boost);
}

static ssize_t boost_store(struct gov_attr_set *attr_set,
			   const char *buf, size_t count)
{
	struct gam_tunables *tunables = to_gam_tunables(attr_set);
	struct gam_policy *g_policy;
	bool enable;

	if (kstrtobool(buf, &enable))
		return -EINVAL;

	WRITE_ONCE(tunables->boost, enable);
	list_for_each_entry(g_policy, &attr_set->policy_list, tunables_hook)
		g_policy->need_freq_update = true;
	return count;
}

static struct governor_attr up_rate_limit_us = __ATTR_RW(up_rate_limit_us);
static struct governor_attr down_rate_limit_us = __ATTR_RW(down_rate_limit_us);
static struct governor_attr hispeed_freq = __ATTR_RW(hispeed_freq);
static struct governor_attr hispeed_load = __ATTR_RW(hispeed_load);
static struct governor_attr floor_freq = __ATTR_RW(floor_freq);
static struct governor_attr util_margin = __ATTR_RW(util_margin);
static struct governor_attr frame_hold_us = __ATTR_RW(frame_hold_us);
static struct governor_attr iowait_boost_enable = __ATTR_RW(iowait_boost_enable);
static struct governor_attr boost = __ATTR_RW(boost);

static struct attribute *gam_attributes[] = {
	&up_rate_limit_us.attr,
	&down_rate_limit_us.attr,
	&hispeed_freq.attr,
	&hispeed_load.attr,
	&floor_freq.attr,
	&util_margin.attr,
	&frame_hold_us.attr,
	&iowait_boost_enable.attr,
	&boost.attr,
	NULL
};

static void gam_tunables_free(struct kobject *kobj)
{
	struct gov_attr_set *attr_set =
		container_of(kobj, struct gov_attr_set, kobj);

	kfree(to_gam_tunables(attr_set));
}

static struct kobj_type gam_tunables_ktype = {
	.default_attrs = gam_attributes,
	.sysfs_ops = &governor_sysfs_ops,
	.release = &gam_tunables_free,
};

/********************** cpufreq governor interface *********************/

static struct cpufreq_governor gaming_gov;

static struct gam_policy *gam_policy_alloc(struct cpufreq_policy *policy)
{
	struct gam_policy *g_policy;

	g_policy = kzalloc(sizeof(*g_policy), GFP_KERNEL);
	if (!g_policy)
		return NULL;

	g_policy->policy = policy;
	raw_spin_lock_init(&g_policy->update_lock);
	return g_policy;
}

static int gam_kthread_create(struct gam_policy *g_policy)
{
	struct task_struct *thread;
	struct sched_param param = { .sched_priority = GAM_KTHREAD_PRIORITY };
	struct cpufreq_policy *policy = g_policy->policy;
	int ret;

	if (policy->fast_switch_enabled)
		return 0;

	kthread_init_work(&g_policy->work, gam_work);
	kthread_init_worker(&g_policy->worker);
	thread = kthread_create(kthread_worker_fn, &g_policy->worker,
				"gamgov:%d",
				cpumask_first(policy->related_cpus));
	if (IS_ERR(thread))
		return PTR_ERR(thread);

	ret = sched_setscheduler_nocheck(thread, SCHED_FIFO, &param);
	if (ret) {
		kthread_stop(thread);
		return ret;
	}

	g_policy->thread = thread;
	if (!policy->dvfs_possible_from_any_cpu)
		kthread_bind_mask(thread, policy->related_cpus);

	init_irq_work(&g_policy->irq_work, gam_irq_work);
	mutex_init(&g_policy->work_lock);
	wake_up_process(thread);
	return 0;
}

static void gam_kthread_stop(struct gam_policy *g_policy)
{
	if (g_policy->policy->fast_switch_enabled)
		return;

	kthread_flush_worker(&g_policy->worker);
	kthread_stop(g_policy->thread);
	mutex_destroy(&g_policy->work_lock);
}

static struct gam_tunables *gam_tunables_alloc(struct gam_policy *g_policy)
{
	struct gam_tunables *tunables;

	tunables = kzalloc(sizeof(*tunables), GFP_KERNEL);
	if (tunables) {
		gov_attr_set_init(&tunables->attr_set, &g_policy->tunables_hook);
		if (!have_governor_per_policy())
			gam_global_tunables = tunables;
	}
	return tunables;
}

static void gam_tunables_save(struct cpufreq_policy *policy,
			      struct gam_tunables *tunables)
{
	int cpu;
	struct gam_tunables *cached = per_cpu(gam_cached_tunables, policy->cpu);

	if (!have_governor_per_policy())
		return;

	if (!cached) {
		cached = kzalloc(sizeof(*tunables), GFP_KERNEL);
		if (!cached)
			return;
		for_each_cpu(cpu, policy->related_cpus)
			per_cpu(gam_cached_tunables, cpu) = cached;
	}

	cached->up_rate_limit_us = tunables->up_rate_limit_us;
	cached->down_rate_limit_us = tunables->down_rate_limit_us;
	cached->hispeed_freq = tunables->hispeed_freq;
	cached->hispeed_load = tunables->hispeed_load;
	cached->floor_freq = tunables->floor_freq;
	cached->util_margin = tunables->util_margin;
	cached->frame_hold_us = tunables->frame_hold_us;
	cached->iowait_boost_enable = tunables->iowait_boost_enable;
	cached->boost = tunables->boost;
}

static void gam_tunables_restore(struct cpufreq_policy *policy)
{
	struct gam_policy *g_policy = policy->governor_data;
	struct gam_tunables *tunables = g_policy->tunables;
	struct gam_tunables *cached = per_cpu(gam_cached_tunables, policy->cpu);

	if (!cached)
		return;

	tunables->up_rate_limit_us = cached->up_rate_limit_us;
	tunables->down_rate_limit_us = cached->down_rate_limit_us;
	tunables->hispeed_freq = cached->hispeed_freq;
	tunables->hispeed_load = cached->hispeed_load;
	tunables->floor_freq = cached->floor_freq;
	tunables->util_margin = cached->util_margin;
	tunables->frame_hold_us = cached->frame_hold_us;
	tunables->iowait_boost_enable = cached->iowait_boost_enable;
	tunables->boost = cached->boost;
}

static int gam_init(struct cpufreq_policy *policy)
{
	struct gam_policy *g_policy;
	struct gam_tunables *tunables;
	unsigned int def_hispeed;
	int ret = 0;

	if (policy->governor_data)
		return -EBUSY;

	cpufreq_enable_fast_switch(policy);

	g_policy = gam_policy_alloc(policy);
	if (!g_policy) {
		ret = -ENOMEM;
		goto disable_fast_switch;
	}

	ret = gam_kthread_create(g_policy);
	if (ret)
		goto free_g_policy;

	mutex_lock(&gam_global_tunables_lock);

	if (gam_global_tunables) {
		if (WARN_ON(have_governor_per_policy())) {
			ret = -EINVAL;
			goto stop_kthread;
		}
		policy->governor_data = g_policy;
		g_policy->tunables = gam_global_tunables;
		gov_attr_set_get(&gam_global_tunables->attr_set,
				 &g_policy->tunables_hook);
		goto out;
	}

	tunables = gam_tunables_alloc(g_policy);
	if (!tunables) {
		ret = -ENOMEM;
		goto stop_kthread;
	}

	def_hispeed = cpufreq_driver_resolve_freq(policy,
			(policy->cpuinfo.max_freq * 80) / 100);
	tunables->up_rate_limit_us = GAM_DEFAULT_UP_RATE_US;
	tunables->down_rate_limit_us = GAM_DEFAULT_DOWN_RATE_US;
	tunables->hispeed_freq = def_hispeed;
	tunables->hispeed_load = GAM_DEFAULT_HISPEED_LOAD;
	tunables->floor_freq = 0;
	tunables->util_margin = GAM_DEFAULT_UTIL_MARGIN;
	tunables->frame_hold_us = GAM_DEFAULT_FRAME_HOLD_US;
	tunables->iowait_boost_enable = true;
	tunables->boost = false;

	policy->governor_data = g_policy;
	g_policy->tunables = tunables;
	gam_stale_ns = sched_ravg_window + (sched_ravg_window >> 3);

	gam_tunables_restore(policy);

	ret = kobject_init_and_add(&tunables->attr_set.kobj,
				   &gam_tunables_ktype,
				   get_governor_parent_kobj(policy), "%s",
				   gaming_gov.name);
	if (ret)
		goto fail;

out:
	mutex_unlock(&gam_global_tunables_lock);
	return 0;

fail:
	kobject_put(&tunables->attr_set.kobj);
	policy->governor_data = NULL;
	if (!have_governor_per_policy())
		gam_global_tunables = NULL;
stop_kthread:
	gam_kthread_stop(g_policy);
	mutex_unlock(&gam_global_tunables_lock);
free_g_policy:
	kfree(g_policy);
disable_fast_switch:
	cpufreq_disable_fast_switch(policy);
	pr_err("initialization failed (error %d)\n", ret);
	return ret;
}

static void gam_exit(struct cpufreq_policy *policy)
{
	struct gam_policy *g_policy = policy->governor_data;
	struct gam_tunables *tunables = g_policy->tunables;
	unsigned int count;

	mutex_lock(&gam_global_tunables_lock);
	count = gov_attr_set_put(&tunables->attr_set, &g_policy->tunables_hook);
	policy->governor_data = NULL;
	if (!count) {
		gam_tunables_save(policy, tunables);
		if (!have_governor_per_policy())
			gam_global_tunables = NULL;
	}
	mutex_unlock(&gam_global_tunables_lock);

	gam_kthread_stop(g_policy);
	kfree(g_policy);
	cpufreq_disable_fast_switch(policy);
}

static int gam_start(struct cpufreq_policy *policy)
{
	struct gam_policy *g_policy = policy->governor_data;
	unsigned int cpu;

	mutex_lock(&g_policy->tunables->attr_set.update_lock);
	g_policy->up_rate_delay_ns =
		(s64)g_policy->tunables->up_rate_limit_us * NSEC_PER_USEC;
	g_policy->down_rate_delay_ns =
		(s64)g_policy->tunables->down_rate_limit_us * NSEC_PER_USEC;
	g_policy->frame_hold_ns =
		(s64)g_policy->tunables->frame_hold_us * NSEC_PER_USEC;
	gam_update_min_rate_limit_ns(g_policy);
	mutex_unlock(&g_policy->tunables->attr_set.update_lock);

	g_policy->last_freq_update_time = 0;
	g_policy->last_high_freq_time = 0;
	g_policy->next_freq = UINT_MAX;
	g_policy->work_in_progress = false;
	g_policy->need_freq_update = false;
	g_policy->cached_raw_freq = 0;
	g_policy->prev_cached_raw_freq = 0;

	for_each_cpu(cpu, policy->cpus) {
		struct gam_cpu *g_cpu = &per_cpu(gam_cpu, cpu);

		memset(g_cpu, 0, sizeof(*g_cpu));
		g_cpu->cpu = cpu;
		g_cpu->g_policy = g_policy;
		g_cpu->iowait_boost_max = policy->cpuinfo.max_freq;
	}

	for_each_cpu(cpu, policy->cpus) {
		struct gam_cpu *g_cpu = &per_cpu(gam_cpu, cpu);

		cpufreq_add_update_util_hook(cpu, &g_cpu->update_util,
					     policy_is_shared(policy) ?
							gam_update_shared :
							gam_update_single);
	}
	return 0;
}

static void gam_stop(struct cpufreq_policy *policy)
{
	struct gam_policy *g_policy = policy->governor_data;
	unsigned int cpu;

	for_each_cpu(cpu, policy->cpus)
		cpufreq_remove_update_util_hook(cpu);

	synchronize_sched();

	if (!policy->fast_switch_enabled) {
		irq_work_sync(&g_policy->irq_work);
		kthread_cancel_work_sync(&g_policy->work);
	}
}

static void gam_limits(struct cpufreq_policy *policy)
{
	struct gam_policy *g_policy = policy->governor_data;
	unsigned long flags;
	unsigned int ret;
	int cpu;

	if (!policy->fast_switch_enabled) {
		mutex_lock(&g_policy->work_lock);
		cpufreq_policy_apply_limits(policy);
		mutex_unlock(&g_policy->work_lock);
	} else {
		raw_spin_lock_irqsave(&g_policy->update_lock, flags);
		ret = cpufreq_policy_apply_limits_fast(policy);
		if (ret && policy->cur != ret) {
			policy->cur = ret;
			for_each_cpu(cpu, policy->cpus)
				trace_cpu_frequency(ret, cpu);
		}
		raw_spin_unlock_irqrestore(&g_policy->update_lock, flags);
	}

	g_policy->need_freq_update = true;
}

static struct cpufreq_governor gaming_gov = {
	.name = "gaming",
	.owner = THIS_MODULE,
	.dynamic_switching = true,
	.init = gam_init,
	.exit = gam_exit,
	.start = gam_start,
	.stop = gam_stop,
	.limits = gam_limits,
};

static int __init gam_register(void)
{
	return cpufreq_register_governor(&gaming_gov);
}
core_initcall(gam_register);
