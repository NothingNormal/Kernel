// SPDX-License-Identifier: GPL-2.0
/*
 * CPUFreq 'pixutil' governor — Responsive UI / EAS scheduler-driven governor
 * with configurable hispeed jump, utilization margin, and optional RT boost
 * gating (rt_freq_boost) for smooth animations with controlled power draw.
 *
 * Exposes per-policy sysfs parameters:
 *   up_rate_limit_us, down_rate_limit_us, hispeed_freq, hispeed_load,
 *   util_margin, rt_freq_boost, iowait_boost_enable
 */

#define pr_fmt(fmt) "cpufreq_pixutil: " fmt

#include <linux/cpufreq.h>
#include <linux/kthread.h>
#include <linux/math64.h>
#include <linux/slab.h>
#include <linux/sched/sysctl.h>
#include <uapi/linux/sched/types.h>
#include <trace/events/power.h>
#include "sched.h"

#define PIX_KTHREAD_PRIORITY		50
#define PIX_DEFAULT_UP_RATE_US		500
#define PIX_DEFAULT_DOWN_RATE_US	20000
#define PIX_DEFAULT_HISPEED_LOAD	85
#define PIX_DEFAULT_UTIL_MARGIN		125

struct pix_tunables {
	struct gov_attr_set attr_set;
	unsigned int up_rate_limit_us;
	unsigned int down_rate_limit_us;
	unsigned int hispeed_freq;
	unsigned int hispeed_load;
	unsigned int util_margin;
	bool rt_freq_boost;
	bool iowait_boost_enable;
};

struct pix_policy {
	struct cpufreq_policy *policy;
	struct pix_tunables *tunables;
	struct list_head tunables_hook;

	raw_spinlock_t update_lock;
	u64 last_freq_update_time;
	s64 min_rate_limit_ns;
	s64 up_rate_delay_ns;
	s64 down_rate_delay_ns;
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

struct pix_cpu {
	struct update_util_data update_util;
	struct pix_policy *p_policy;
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

static DEFINE_PER_CPU(struct pix_cpu, pix_cpu);
static unsigned int pix_stale_ns;
static DEFINE_PER_CPU(struct pix_tunables *, pix_cached_tunables);
static struct pix_tunables *pix_global_tunables;
static DEFINE_MUTEX(pix_global_tunables_lock);
static DEFINE_MUTEX(pix_min_rate_lock);

static inline struct pix_tunables *to_pix_tunables(struct gov_attr_set *attr_set)
{
	return container_of(attr_set, struct pix_tunables, attr_set);
}

static void pix_update_min_rate_limit_ns(struct pix_policy *p_policy)
{
	mutex_lock(&pix_min_rate_lock);
	p_policy->min_rate_limit_ns = min(p_policy->up_rate_delay_ns,
					  p_policy->down_rate_delay_ns);
	mutex_unlock(&pix_min_rate_lock);
}

static bool pix_should_update_freq(struct pix_policy *p_policy, u64 time)
{
	s64 delta_ns;

	if (p_policy->policy->fast_switch_enabled &&
	    !cpufreq_can_do_remote_dvfs(p_policy->policy))
		return false;

	if (unlikely(p_policy->need_freq_update)) {
		p_policy->need_freq_update = false;
		p_policy->next_freq = UINT_MAX;
		return true;
	}

	if (p_policy->work_in_progress)
		return true;

	delta_ns = time - p_policy->last_freq_update_time;
	return delta_ns >= p_policy->min_rate_limit_ns;
}

static bool pix_up_down_rate_limit(struct pix_policy *p_policy, u64 time,
				   unsigned int next_freq)
{
	s64 delta_ns = time - p_policy->last_freq_update_time;

	if (p_policy->next_freq == UINT_MAX)
		return false;

	if (next_freq > p_policy->next_freq &&
	    delta_ns < p_policy->up_rate_delay_ns)
		return true;

	if (next_freq < p_policy->next_freq &&
	    delta_ns < p_policy->down_rate_delay_ns)
		return true;

	return false;
}

static void pix_update_commit(struct pix_policy *p_policy, u64 time,
			      unsigned int next_freq)
{
	struct cpufreq_policy *policy = p_policy->policy;

	if (p_policy->next_freq == next_freq)
		return;

	if (pix_up_down_rate_limit(p_policy, time, next_freq)) {
		p_policy->cached_raw_freq = p_policy->prev_cached_raw_freq;
		return;
	}

	p_policy->next_freq = next_freq;
	p_policy->last_freq_update_time = time;

	if (policy->fast_switch_enabled) {
		next_freq = cpufreq_driver_fast_switch(policy, next_freq);
		if (!next_freq)
			return;
		policy->cur = next_freq;
	} else {
		p_policy->work_in_progress = true;
		irq_work_queue(&p_policy->irq_work);
	}
}

static unsigned int pix_get_next_freq(struct pix_policy *p_policy,
				      unsigned long util, unsigned long max)
{
	struct cpufreq_policy *policy = p_policy->policy;
	struct pix_tunables *tunables = p_policy->tunables;
	unsigned int base_freq = arch_scale_freq_invariant() ?
				 policy->cpuinfo.max_freq : policy->cur;
	unsigned int margin = READ_ONCE(tunables->util_margin);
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

	freq = clamp(freq, policy->min, policy->max);

	if (freq == p_policy->cached_raw_freq && p_policy->next_freq != UINT_MAX)
		return p_policy->next_freq;

	p_policy->prev_cached_raw_freq = p_policy->cached_raw_freq;
	p_policy->cached_raw_freq = freq;

	return cpufreq_driver_resolve_freq(policy, freq);
}

static void pix_get_util(unsigned long *util, unsigned long *max, int cpu)
{
	struct rq *rq = cpu_rq(cpu);
	struct pix_cpu *loadcpu = &per_cpu(pix_cpu, cpu);

	*max = arch_scale_cpu_capacity(NULL, cpu);
	*util = boosted_cpu_util(cpu, &loadcpu->walt_load);
#ifdef CONFIG_UCLAMP_TASK
	*util = uclamp_util_with(rq, *util, NULL);
#endif
}

static void pix_set_iowait_boost(struct pix_cpu *p_cpu, u64 time,
				 unsigned int flags)
{
	struct pix_policy *p_policy = p_cpu->p_policy;

	if (!READ_ONCE(p_policy->tunables->iowait_boost_enable))
		return;

	if (p_cpu->iowait_boost) {
		s64 delta_ns = time - p_cpu->last_update;

		if (delta_ns > TICK_NSEC) {
			p_cpu->iowait_boost = 0;
			p_cpu->iowait_boost_pending = false;
		}
	}

	if (flags & SCHED_CPUFREQ_IOWAIT) {
		if (p_cpu->iowait_boost_pending)
			return;

		p_cpu->iowait_boost_pending = true;
		if (p_cpu->iowait_boost) {
			p_cpu->iowait_boost <<= 1;
			if (p_cpu->iowait_boost > p_cpu->iowait_boost_max)
				p_cpu->iowait_boost = p_cpu->iowait_boost_max;
		} else {
			p_cpu->iowait_boost = p_policy->policy->min;
		}
	}
}

static void pix_iowait_boost(struct pix_cpu *p_cpu, unsigned long *util,
			     unsigned long *max)
{
	unsigned int boost_util, boost_max;

	if (!p_cpu->iowait_boost)
		return;

	if (p_cpu->iowait_boost_pending) {
		p_cpu->iowait_boost_pending = false;
	} else {
		p_cpu->iowait_boost >>= 1;
		if (p_cpu->iowait_boost < p_cpu->p_policy->policy->min) {
			p_cpu->iowait_boost = 0;
			return;
		}
	}

	boost_util = p_cpu->iowait_boost;
	boost_max = p_cpu->iowait_boost_max;

	if (*util * boost_max < *max * boost_util) {
		*util = boost_util;
		*max = boost_max;
	}
}

#ifdef CONFIG_NO_HZ_COMMON
static bool pix_cpu_is_busy(struct pix_cpu *p_cpu)
{
	unsigned long idle_calls = tick_nohz_get_idle_calls_cpu(p_cpu->cpu);
	bool ret = idle_calls == p_cpu->saved_idle_calls;

	p_cpu->saved_idle_calls = idle_calls;
	return ret;
}
#else
static inline bool pix_cpu_is_busy(struct pix_cpu *p_cpu) { return false; }
#endif

static void pix_update_single(struct update_util_data *hook, u64 time,
			      unsigned int flags)
{
	struct pix_cpu *p_cpu = container_of(hook, struct pix_cpu, update_util);
	struct pix_policy *p_policy = p_cpu->p_policy;
	struct cpufreq_policy *policy = p_policy->policy;
	bool rt_boost = READ_ONCE(p_policy->tunables->rt_freq_boost);
	unsigned long util, max;
	unsigned int next_f;
	bool busy;

	if (flags & SCHED_CPUFREQ_PL)
		return;

	pix_set_iowait_boost(p_cpu, time, flags);
	p_cpu->last_update = time;

	if (!pix_should_update_freq(p_policy, time))
		return;

	busy = pix_cpu_is_busy(p_cpu);

	if (rt_boost && (flags & SCHED_CPUFREQ_RT_DL)) {
		p_policy->cached_raw_freq = p_policy->prev_cached_raw_freq;
		next_f = cpufreq_driver_resolve_freq(policy, policy->max);
	} else {
		pix_get_util(&util, &max, p_cpu->cpu);
		pix_iowait_boost(p_cpu, &util, &max);
		next_f = pix_get_next_freq(p_policy, util, max);

		if (busy && next_f < p_policy->next_freq &&
		    p_policy->next_freq != UINT_MAX) {
			next_f = p_policy->next_freq;
			p_policy->cached_raw_freq = p_policy->prev_cached_raw_freq;
		}
	}

	pix_update_commit(p_policy, time, next_f);
}

static unsigned int pix_next_freq_shared(struct pix_cpu *p_cpu, u64 time)
{
	struct pix_policy *p_policy = p_cpu->p_policy;
	struct cpufreq_policy *policy = p_policy->policy;
	bool rt_boost = READ_ONCE(p_policy->tunables->rt_freq_boost);
	unsigned long util = 0, max = 1;
	unsigned int j;

	for_each_cpu(j, policy->cpus) {
		struct pix_cpu *j_cpu = &per_cpu(pix_cpu, j);
		unsigned long j_util, j_max;
		s64 delta_ns = time - j_cpu->last_update;

		if (delta_ns > pix_stale_ns) {
			j_cpu->iowait_boost = 0;
			j_cpu->iowait_boost_pending = false;
			continue;
		}

		if (rt_boost && (j_cpu->flags & SCHED_CPUFREQ_RT_DL)) {
			p_policy->cached_raw_freq = p_policy->prev_cached_raw_freq;
			return cpufreq_driver_resolve_freq(policy, policy->max);
		}

		j_util = j_cpu->util;
		j_max = j_cpu->max;
		if (j_util * max > j_max * util) {
			util = j_util;
			max = j_max;
		}

		pix_iowait_boost(j_cpu, &util, &max);
	}

	return pix_get_next_freq(p_policy, util, max);
}

static void pix_update_shared(struct update_util_data *hook, u64 time,
			      unsigned int flags)
{
	struct pix_cpu *p_cpu = container_of(hook, struct pix_cpu, update_util);
	struct pix_policy *p_policy = p_cpu->p_policy;
	struct cpufreq_policy *policy = p_policy->policy;
	bool rt_boost = READ_ONCE(p_policy->tunables->rt_freq_boost);
	unsigned long util, max;
	unsigned int next_f;

	if (flags & SCHED_CPUFREQ_PL)
		return;

	pix_get_util(&util, &max, p_cpu->cpu);

	raw_spin_lock(&p_policy->update_lock);

	p_cpu->util = util;
	p_cpu->max = max;
	p_cpu->flags = flags;

	pix_set_iowait_boost(p_cpu, time, flags);
	p_cpu->last_update = time;

	if (pix_should_update_freq(p_policy, time) &&
	    !(flags & SCHED_CPUFREQ_CONTINUE)) {
		if (rt_boost && (flags & SCHED_CPUFREQ_RT_DL)) {
			next_f = cpufreq_driver_resolve_freq(policy, policy->max);
			p_policy->cached_raw_freq = p_policy->prev_cached_raw_freq;
		} else {
			next_f = pix_next_freq_shared(p_cpu, time);
		}
		pix_update_commit(p_policy, time, next_f);
	}

	raw_spin_unlock(&p_policy->update_lock);
}

static void pix_work(struct kthread_work *work)
{
	struct pix_policy *p_policy = container_of(work, struct pix_policy, work);

	mutex_lock(&p_policy->work_lock);
	__cpufreq_driver_target(p_policy->policy, p_policy->next_freq,
				CPUFREQ_RELATION_L);
	mutex_unlock(&p_policy->work_lock);

	p_policy->work_in_progress = false;
}

static void pix_irq_work(struct irq_work *irq_work)
{
	struct pix_policy *p_policy =
		container_of(irq_work, struct pix_policy, irq_work);

	kthread_queue_work(&p_policy->worker, &p_policy->work);
}

/************************** sysfs interface ************************/

static ssize_t up_rate_limit_us_show(struct gov_attr_set *attr_set, char *buf)
{
	return sprintf(buf, "%u\n", to_pix_tunables(attr_set)->up_rate_limit_us);
}

static ssize_t up_rate_limit_us_store(struct gov_attr_set *attr_set,
				      const char *buf, size_t count)
{
	struct pix_tunables *tunables = to_pix_tunables(attr_set);
	struct pix_policy *p_policy;
	unsigned int val;

	if (kstrtouint(buf, 10, &val))
		return -EINVAL;

	tunables->up_rate_limit_us = val;
	list_for_each_entry(p_policy, &attr_set->policy_list, tunables_hook) {
		p_policy->up_rate_delay_ns = (s64)val * NSEC_PER_USEC;
		pix_update_min_rate_limit_ns(p_policy);
	}
	return count;
}

static ssize_t down_rate_limit_us_show(struct gov_attr_set *attr_set, char *buf)
{
	return sprintf(buf, "%u\n", to_pix_tunables(attr_set)->down_rate_limit_us);
}

static ssize_t down_rate_limit_us_store(struct gov_attr_set *attr_set,
					const char *buf, size_t count)
{
	struct pix_tunables *tunables = to_pix_tunables(attr_set);
	struct pix_policy *p_policy;
	unsigned int val;

	if (kstrtouint(buf, 10, &val))
		return -EINVAL;

	tunables->down_rate_limit_us = val;
	list_for_each_entry(p_policy, &attr_set->policy_list, tunables_hook) {
		p_policy->down_rate_delay_ns = (s64)val * NSEC_PER_USEC;
		pix_update_min_rate_limit_ns(p_policy);
	}
	return count;
}

static ssize_t hispeed_freq_show(struct gov_attr_set *attr_set, char *buf)
{
	return sprintf(buf, "%u\n", to_pix_tunables(attr_set)->hispeed_freq);
}

static ssize_t hispeed_freq_store(struct gov_attr_set *attr_set,
				  const char *buf, size_t count)
{
	struct pix_tunables *tunables = to_pix_tunables(attr_set);
	unsigned int val;

	if (kstrtouint(buf, 10, &val))
		return -EINVAL;

	WRITE_ONCE(tunables->hispeed_freq, val);
	return count;
}

static ssize_t hispeed_load_show(struct gov_attr_set *attr_set, char *buf)
{
	return sprintf(buf, "%u\n", to_pix_tunables(attr_set)->hispeed_load);
}

static ssize_t hispeed_load_store(struct gov_attr_set *attr_set,
				  const char *buf, size_t count)
{
	struct pix_tunables *tunables = to_pix_tunables(attr_set);
	unsigned int val;

	if (kstrtouint(buf, 10, &val) || val > 100)
		return -EINVAL;

	WRITE_ONCE(tunables->hispeed_load, val);
	return count;
}

static ssize_t util_margin_show(struct gov_attr_set *attr_set, char *buf)
{
	return sprintf(buf, "%u\n", to_pix_tunables(attr_set)->util_margin);
}

static ssize_t util_margin_store(struct gov_attr_set *attr_set,
				 const char *buf, size_t count)
{
	struct pix_tunables *tunables = to_pix_tunables(attr_set);
	unsigned int val;

	if (kstrtouint(buf, 10, &val) || val < 100 || val > 200)
		return -EINVAL;

	WRITE_ONCE(tunables->util_margin, val);
	return count;
}

static ssize_t rt_freq_boost_show(struct gov_attr_set *attr_set, char *buf)
{
	return sprintf(buf, "%u\n", to_pix_tunables(attr_set)->rt_freq_boost);
}

static ssize_t rt_freq_boost_store(struct gov_attr_set *attr_set,
				   const char *buf, size_t count)
{
	struct pix_tunables *tunables = to_pix_tunables(attr_set);
	bool enable;

	if (kstrtobool(buf, &enable))
		return -EINVAL;

	WRITE_ONCE(tunables->rt_freq_boost, enable);
	return count;
}

static ssize_t iowait_boost_enable_show(struct gov_attr_set *attr_set, char *buf)
{
	return sprintf(buf, "%u\n",
		       to_pix_tunables(attr_set)->iowait_boost_enable);
}

static ssize_t iowait_boost_enable_store(struct gov_attr_set *attr_set,
					 const char *buf, size_t count)
{
	struct pix_tunables *tunables = to_pix_tunables(attr_set);
	bool enable;

	if (kstrtobool(buf, &enable))
		return -EINVAL;

	WRITE_ONCE(tunables->iowait_boost_enable, enable);
	return count;
}

static struct governor_attr up_rate_limit_us = __ATTR_RW(up_rate_limit_us);
static struct governor_attr down_rate_limit_us = __ATTR_RW(down_rate_limit_us);
static struct governor_attr hispeed_freq = __ATTR_RW(hispeed_freq);
static struct governor_attr hispeed_load = __ATTR_RW(hispeed_load);
static struct governor_attr util_margin = __ATTR_RW(util_margin);
static struct governor_attr rt_freq_boost = __ATTR_RW(rt_freq_boost);
static struct governor_attr iowait_boost_enable = __ATTR_RW(iowait_boost_enable);

static struct attribute *pix_attributes[] = {
	&up_rate_limit_us.attr,
	&down_rate_limit_us.attr,
	&hispeed_freq.attr,
	&hispeed_load.attr,
	&util_margin.attr,
	&rt_freq_boost.attr,
	&iowait_boost_enable.attr,
	NULL
};

static void pix_tunables_free(struct kobject *kobj)
{
	struct gov_attr_set *attr_set =
		container_of(kobj, struct gov_attr_set, kobj);

	kfree(to_pix_tunables(attr_set));
}

static struct kobj_type pix_tunables_ktype = {
	.default_attrs = pix_attributes,
	.sysfs_ops = &governor_sysfs_ops,
	.release = &pix_tunables_free,
};

/********************** cpufreq governor interface *********************/

static struct cpufreq_governor pixutil_gov;

static struct pix_policy *pix_policy_alloc(struct cpufreq_policy *policy)
{
	struct pix_policy *p_policy;

	p_policy = kzalloc(sizeof(*p_policy), GFP_KERNEL);
	if (!p_policy)
		return NULL;

	p_policy->policy = policy;
	raw_spin_lock_init(&p_policy->update_lock);
	return p_policy;
}

static int pix_kthread_create(struct pix_policy *p_policy)
{
	struct task_struct *thread;
	struct sched_param param = { .sched_priority = PIX_KTHREAD_PRIORITY };
	struct cpufreq_policy *policy = p_policy->policy;
	int ret;

	if (policy->fast_switch_enabled)
		return 0;

	kthread_init_work(&p_policy->work, pix_work);
	kthread_init_worker(&p_policy->worker);
	thread = kthread_create(kthread_worker_fn, &p_policy->worker,
				"pixgov:%d",
				cpumask_first(policy->related_cpus));
	if (IS_ERR(thread))
		return PTR_ERR(thread);

	ret = sched_setscheduler_nocheck(thread, SCHED_FIFO, &param);
	if (ret) {
		kthread_stop(thread);
		return ret;
	}

	p_policy->thread = thread;
	if (!policy->dvfs_possible_from_any_cpu)
		kthread_bind_mask(thread, policy->related_cpus);

	init_irq_work(&p_policy->irq_work, pix_irq_work);
	mutex_init(&p_policy->work_lock);
	wake_up_process(thread);
	return 0;
}

static void pix_kthread_stop(struct pix_policy *p_policy)
{
	if (p_policy->policy->fast_switch_enabled)
		return;

	kthread_flush_worker(&p_policy->worker);
	kthread_stop(p_policy->thread);
	mutex_destroy(&p_policy->work_lock);
}

static struct pix_tunables *pix_tunables_alloc(struct pix_policy *p_policy)
{
	struct pix_tunables *tunables;

	tunables = kzalloc(sizeof(*tunables), GFP_KERNEL);
	if (tunables) {
		gov_attr_set_init(&tunables->attr_set, &p_policy->tunables_hook);
		if (!have_governor_per_policy())
			pix_global_tunables = tunables;
	}
	return tunables;
}

static void pix_tunables_save(struct cpufreq_policy *policy,
			      struct pix_tunables *tunables)
{
	int cpu;
	struct pix_tunables *cached = per_cpu(pix_cached_tunables, policy->cpu);

	if (!have_governor_per_policy())
		return;

	if (!cached) {
		cached = kzalloc(sizeof(*tunables), GFP_KERNEL);
		if (!cached)
			return;
		for_each_cpu(cpu, policy->related_cpus)
			per_cpu(pix_cached_tunables, cpu) = cached;
	}

	cached->up_rate_limit_us = tunables->up_rate_limit_us;
	cached->down_rate_limit_us = tunables->down_rate_limit_us;
	cached->hispeed_freq = tunables->hispeed_freq;
	cached->hispeed_load = tunables->hispeed_load;
	cached->util_margin = tunables->util_margin;
	cached->rt_freq_boost = tunables->rt_freq_boost;
	cached->iowait_boost_enable = tunables->iowait_boost_enable;
}

static void pix_tunables_restore(struct cpufreq_policy *policy)
{
	struct pix_policy *p_policy = policy->governor_data;
	struct pix_tunables *tunables = p_policy->tunables;
	struct pix_tunables *cached = per_cpu(pix_cached_tunables, policy->cpu);

	if (!cached)
		return;

	tunables->up_rate_limit_us = cached->up_rate_limit_us;
	tunables->down_rate_limit_us = cached->down_rate_limit_us;
	tunables->hispeed_freq = cached->hispeed_freq;
	tunables->hispeed_load = cached->hispeed_load;
	tunables->util_margin = cached->util_margin;
	tunables->rt_freq_boost = cached->rt_freq_boost;
	tunables->iowait_boost_enable = cached->iowait_boost_enable;
}

static int pix_init(struct cpufreq_policy *policy)
{
	struct pix_policy *p_policy;
	struct pix_tunables *tunables;
	unsigned int def_hispeed;
	int ret = 0;

	if (policy->governor_data)
		return -EBUSY;

	cpufreq_enable_fast_switch(policy);

	p_policy = pix_policy_alloc(policy);
	if (!p_policy) {
		ret = -ENOMEM;
		goto disable_fast_switch;
	}

	ret = pix_kthread_create(p_policy);
	if (ret)
		goto free_p_policy;

	mutex_lock(&pix_global_tunables_lock);

	if (pix_global_tunables) {
		if (WARN_ON(have_governor_per_policy())) {
			ret = -EINVAL;
			goto stop_kthread;
		}
		policy->governor_data = p_policy;
		p_policy->tunables = pix_global_tunables;
		gov_attr_set_get(&pix_global_tunables->attr_set,
				 &p_policy->tunables_hook);
		goto out;
	}

	tunables = pix_tunables_alloc(p_policy);
	if (!tunables) {
		ret = -ENOMEM;
		goto stop_kthread;
	}

	def_hispeed = cpufreq_driver_resolve_freq(policy,
			(policy->cpuinfo.max_freq * 75) / 100);
	tunables->up_rate_limit_us = PIX_DEFAULT_UP_RATE_US;
	tunables->down_rate_limit_us = PIX_DEFAULT_DOWN_RATE_US;
	tunables->hispeed_freq = def_hispeed;
	tunables->hispeed_load = PIX_DEFAULT_HISPEED_LOAD;
	tunables->util_margin = PIX_DEFAULT_UTIL_MARGIN;
	tunables->rt_freq_boost = true;
	tunables->iowait_boost_enable = true;

	policy->governor_data = p_policy;
	p_policy->tunables = tunables;
	pix_stale_ns = sched_ravg_window + (sched_ravg_window >> 3);

	pix_tunables_restore(policy);

	ret = kobject_init_and_add(&tunables->attr_set.kobj,
				   &pix_tunables_ktype,
				   get_governor_parent_kobj(policy), "%s",
				   pixutil_gov.name);
	if (ret)
		goto fail;

out:
	mutex_unlock(&pix_global_tunables_lock);
	return 0;

fail:
	kobject_put(&tunables->attr_set.kobj);
	policy->governor_data = NULL;
	if (!have_governor_per_policy())
		pix_global_tunables = NULL;
stop_kthread:
	pix_kthread_stop(p_policy);
	mutex_unlock(&pix_global_tunables_lock);
free_p_policy:
	kfree(p_policy);
disable_fast_switch:
	cpufreq_disable_fast_switch(policy);
	pr_err("initialization failed (error %d)\n", ret);
	return ret;
}

static void pix_exit(struct cpufreq_policy *policy)
{
	struct pix_policy *p_policy = policy->governor_data;
	struct pix_tunables *tunables = p_policy->tunables;
	unsigned int count;

	mutex_lock(&pix_global_tunables_lock);
	count = gov_attr_set_put(&tunables->attr_set, &p_policy->tunables_hook);
	policy->governor_data = NULL;
	if (!count) {
		pix_tunables_save(policy, tunables);
		if (!have_governor_per_policy())
			pix_global_tunables = NULL;
	}
	mutex_unlock(&pix_global_tunables_lock);

	pix_kthread_stop(p_policy);
	kfree(p_policy);
	cpufreq_disable_fast_switch(policy);
}

static int pix_start(struct cpufreq_policy *policy)
{
	struct pix_policy *p_policy = policy->governor_data;
	unsigned int cpu;

	mutex_lock(&p_policy->tunables->attr_set.update_lock);
	p_policy->up_rate_delay_ns =
		(s64)p_policy->tunables->up_rate_limit_us * NSEC_PER_USEC;
	p_policy->down_rate_delay_ns =
		(s64)p_policy->tunables->down_rate_limit_us * NSEC_PER_USEC;
	pix_update_min_rate_limit_ns(p_policy);
	mutex_unlock(&p_policy->tunables->attr_set.update_lock);

	p_policy->last_freq_update_time = 0;
	p_policy->next_freq = UINT_MAX;
	p_policy->work_in_progress = false;
	p_policy->need_freq_update = false;
	p_policy->cached_raw_freq = 0;
	p_policy->prev_cached_raw_freq = 0;

	for_each_cpu(cpu, policy->cpus) {
		struct pix_cpu *p_cpu = &per_cpu(pix_cpu, cpu);

		memset(p_cpu, 0, sizeof(*p_cpu));
		p_cpu->cpu = cpu;
		p_cpu->p_policy = p_policy;
		p_cpu->iowait_boost_max = policy->cpuinfo.max_freq;
	}

	for_each_cpu(cpu, policy->cpus) {
		struct pix_cpu *p_cpu = &per_cpu(pix_cpu, cpu);

		cpufreq_add_update_util_hook(cpu, &p_cpu->update_util,
					     policy_is_shared(policy) ?
							pix_update_shared :
							pix_update_single);
	}
	return 0;
}

static void pix_stop(struct cpufreq_policy *policy)
{
	struct pix_policy *p_policy = policy->governor_data;
	unsigned int cpu;

	for_each_cpu(cpu, policy->cpus)
		cpufreq_remove_update_util_hook(cpu);

	synchronize_sched();

	if (!policy->fast_switch_enabled) {
		irq_work_sync(&p_policy->irq_work);
		kthread_cancel_work_sync(&p_policy->work);
	}
}

static void pix_limits(struct cpufreq_policy *policy)
{
	struct pix_policy *p_policy = policy->governor_data;
	unsigned long flags;
	unsigned int ret;
	int cpu;

	if (!policy->fast_switch_enabled) {
		mutex_lock(&p_policy->work_lock);
		cpufreq_policy_apply_limits(policy);
		mutex_unlock(&p_policy->work_lock);
	} else {
		raw_spin_lock_irqsave(&p_policy->update_lock, flags);
		ret = cpufreq_policy_apply_limits_fast(policy);
		if (ret && policy->cur != ret) {
			policy->cur = ret;
			for_each_cpu(cpu, policy->cpus)
				trace_cpu_frequency(ret, cpu);
		}
		raw_spin_unlock_irqrestore(&p_policy->update_lock, flags);
	}

	p_policy->need_freq_update = true;
}

static struct cpufreq_governor pixutil_gov = {
	.name = "pixutil",
	.owner = THIS_MODULE,
	.dynamic_switching = true,
	.init = pix_init,
	.exit = pix_exit,
	.start = pix_start,
	.stop = pix_stop,
	.limits = pix_limits,
};

static int __init pix_register(void)
{
	return cpufreq_register_governor(&pixutil_gov);
}
core_initcall(pix_register);
