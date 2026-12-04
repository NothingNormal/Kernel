// SPDX-License-Identifier: GPL-2.0
/*
 * CPUFreq 'schedsave' governor — Battery-oriented scheduler-driven governor
 * with a soft frequency cap (soft_max_freq) and overload escape threshold
 * (overload_threshold) so battery life is maximized without UI freezes.
 *
 * Exposes per-policy sysfs parameters:
 *   up_rate_limit_us, down_rate_limit_us, soft_max_freq,
 *   overload_threshold, util_margin, iowait_boost_enable
 */

#define pr_fmt(fmt) "cpufreq_schedsave: " fmt

#include <linux/cpufreq.h>
#include <linux/kthread.h>
#include <linux/math64.h>
#include <linux/slab.h>
#include <linux/sched/sysctl.h>
#include <uapi/linux/sched/types.h>
#include <trace/events/power.h>
#include "sched.h"

#define SAV_KTHREAD_PRIORITY		50
#define SAV_DEFAULT_UP_RATE_US		4000
#define SAV_DEFAULT_DOWN_RATE_US	2000
#define SAV_DEFAULT_OVERLOAD_THRESH	95
#define SAV_DEFAULT_UTIL_MARGIN		105

struct sav_tunables {
	struct gov_attr_set attr_set;
	unsigned int up_rate_limit_us;
	unsigned int down_rate_limit_us;
	unsigned int soft_max_freq;
	unsigned int overload_threshold;
	unsigned int util_margin;
	bool iowait_boost_enable;
};

struct sav_policy {
	struct cpufreq_policy *policy;
	struct sav_tunables *tunables;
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

struct sav_cpu {
	struct update_util_data update_util;
	struct sav_policy *s_policy;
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

static DEFINE_PER_CPU(struct sav_cpu, sav_cpu);
static unsigned int sav_stale_ns;
static DEFINE_PER_CPU(struct sav_tunables *, sav_cached_tunables);
static struct sav_tunables *sav_global_tunables;
static DEFINE_MUTEX(sav_global_tunables_lock);
static DEFINE_MUTEX(sav_min_rate_lock);

static inline struct sav_tunables *to_sav_tunables(struct gov_attr_set *attr_set)
{
	return container_of(attr_set, struct sav_tunables, attr_set);
}

static void sav_update_min_rate_limit_ns(struct sav_policy *s_policy)
{
	mutex_lock(&sav_min_rate_lock);
	s_policy->min_rate_limit_ns = min(s_policy->up_rate_delay_ns,
					  s_policy->down_rate_delay_ns);
	mutex_unlock(&sav_min_rate_lock);
}

static bool sav_should_update_freq(struct sav_policy *s_policy, u64 time)
{
	s64 delta_ns;

	if (s_policy->policy->fast_switch_enabled &&
	    !cpufreq_can_do_remote_dvfs(s_policy->policy))
		return false;

	if (unlikely(s_policy->need_freq_update)) {
		s_policy->need_freq_update = false;
		s_policy->next_freq = UINT_MAX;
		return true;
	}

	if (s_policy->work_in_progress)
		return true;

	delta_ns = time - s_policy->last_freq_update_time;
	return delta_ns >= s_policy->min_rate_limit_ns;
}

static bool sav_up_down_rate_limit(struct sav_policy *s_policy, u64 time,
				   unsigned int next_freq)
{
	s64 delta_ns = time - s_policy->last_freq_update_time;

	if (s_policy->next_freq == UINT_MAX)
		return false;

	if (next_freq > s_policy->next_freq &&
	    delta_ns < s_policy->up_rate_delay_ns)
		return true;

	if (next_freq < s_policy->next_freq &&
	    delta_ns < s_policy->down_rate_delay_ns)
		return true;

	return false;
}

static void sav_update_commit(struct sav_policy *s_policy, u64 time,
			      unsigned int next_freq)
{
	struct cpufreq_policy *policy = s_policy->policy;

	if (s_policy->next_freq == next_freq)
		return;

	if (sav_up_down_rate_limit(s_policy, time, next_freq)) {
		s_policy->cached_raw_freq = s_policy->prev_cached_raw_freq;
		return;
	}

	s_policy->next_freq = next_freq;
	s_policy->last_freq_update_time = time;

	if (policy->fast_switch_enabled) {
		next_freq = cpufreq_driver_fast_switch(policy, next_freq);
		if (!next_freq)
			return;
		policy->cur = next_freq;
	} else {
		s_policy->work_in_progress = true;
		irq_work_queue(&s_policy->irq_work);
	}
}

static unsigned int sav_get_next_freq(struct sav_policy *s_policy,
				      unsigned long util, unsigned long max)
{
	struct cpufreq_policy *policy = s_policy->policy;
	struct sav_tunables *tunables = s_policy->tunables;
	unsigned int base_freq = arch_scale_freq_invariant() ?
				 policy->cpuinfo.max_freq : policy->cur;
	unsigned int margin = READ_ONCE(tunables->util_margin);
	unsigned int soft_max = READ_ONCE(tunables->soft_max_freq);
	unsigned int overload = READ_ONCE(tunables->overload_threshold);
	unsigned int freq;
	u64 raw;

	if (unlikely(!max))
		max = 1;

	raw = div64_u64((u64)base_freq * margin * util, (u64)max * 100ULL);
	freq = (raw > policy->cpuinfo.max_freq) ? policy->cpuinfo.max_freq :
						  (unsigned int)raw;

	/* Cap frequency at soft_max_freq unless utilization exceeds overload */
	if (soft_max && freq > soft_max &&
	    util * 100UL < max * (unsigned long)overload)
		freq = soft_max;

	freq = clamp(freq, policy->min, policy->max);

	if (freq == s_policy->cached_raw_freq && s_policy->next_freq != UINT_MAX)
		return s_policy->next_freq;

	s_policy->prev_cached_raw_freq = s_policy->cached_raw_freq;
	s_policy->cached_raw_freq = freq;

	return cpufreq_driver_resolve_freq(policy, freq);
}

static void sav_get_util(unsigned long *util, unsigned long *max, int cpu)
{
	struct rq *rq = cpu_rq(cpu);
	struct sav_cpu *loadcpu = &per_cpu(sav_cpu, cpu);

	*max = arch_scale_cpu_capacity(NULL, cpu);
	*util = boosted_cpu_util(cpu, &loadcpu->walt_load);
#ifdef CONFIG_UCLAMP_TASK
	*util = uclamp_util_with(rq, *util, NULL);
#endif
}

static void sav_set_iowait_boost(struct sav_cpu *s_cpu, u64 time,
				 unsigned int flags)
{
	struct sav_policy *s_policy = s_cpu->s_policy;

	if (!READ_ONCE(s_policy->tunables->iowait_boost_enable))
		return;

	if (s_cpu->iowait_boost) {
		s64 delta_ns = time - s_cpu->last_update;

		if (delta_ns > TICK_NSEC) {
			s_cpu->iowait_boost = 0;
			s_cpu->iowait_boost_pending = false;
		}
	}

	if (flags & SCHED_CPUFREQ_IOWAIT) {
		if (s_cpu->iowait_boost_pending)
			return;

		s_cpu->iowait_boost_pending = true;
		if (s_cpu->iowait_boost) {
			s_cpu->iowait_boost <<= 1;
			if (s_cpu->iowait_boost > s_cpu->iowait_boost_max)
				s_cpu->iowait_boost = s_cpu->iowait_boost_max;
		} else {
			s_cpu->iowait_boost = s_policy->policy->min;
		}
	}
}

static void sav_iowait_boost(struct sav_cpu *s_cpu, unsigned long *util,
			     unsigned long *max)
{
	unsigned int boost_util, boost_max;

	if (!s_cpu->iowait_boost)
		return;

	if (s_cpu->iowait_boost_pending) {
		s_cpu->iowait_boost_pending = false;
	} else {
		s_cpu->iowait_boost >>= 1;
		if (s_cpu->iowait_boost < s_cpu->s_policy->policy->min) {
			s_cpu->iowait_boost = 0;
			return;
		}
	}

	boost_util = s_cpu->iowait_boost;
	boost_max = s_cpu->iowait_boost_max;

	if (*util * boost_max < *max * boost_util) {
		*util = boost_util;
		*max = boost_max;
	}
}

static void sav_update_single(struct update_util_data *hook, u64 time,
			      unsigned int flags)
{
	struct sav_cpu *s_cpu = container_of(hook, struct sav_cpu, update_util);
	struct sav_policy *s_policy = s_cpu->s_policy;
	unsigned long util, max;
	unsigned int next_f;

	if (flags & SCHED_CPUFREQ_PL)
		return;

	sav_set_iowait_boost(s_cpu, time, flags);
	s_cpu->last_update = time;

	if (!sav_should_update_freq(s_policy, time))
		return;

	sav_get_util(&util, &max, s_cpu->cpu);
	sav_iowait_boost(s_cpu, &util, &max);
	next_f = sav_get_next_freq(s_policy, util, max);

	sav_update_commit(s_policy, time, next_f);
}

static unsigned int sav_next_freq_shared(struct sav_cpu *s_cpu, u64 time)
{
	struct sav_policy *s_policy = s_cpu->s_policy;
	struct cpufreq_policy *policy = s_policy->policy;
	unsigned long util = 0, max = 1;
	unsigned int j;

	for_each_cpu(j, policy->cpus) {
		struct sav_cpu *j_cpu = &per_cpu(sav_cpu, j);
		unsigned long j_util, j_max;
		s64 delta_ns = time - j_cpu->last_update;

		if (delta_ns > sav_stale_ns) {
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

		sav_iowait_boost(j_cpu, &util, &max);
	}

	return sav_get_next_freq(s_policy, util, max);
}

static void sav_update_shared(struct update_util_data *hook, u64 time,
			      unsigned int flags)
{
	struct sav_cpu *s_cpu = container_of(hook, struct sav_cpu, update_util);
	struct sav_policy *s_policy = s_cpu->s_policy;
	unsigned long util, max;
	unsigned int next_f;

	if (flags & SCHED_CPUFREQ_PL)
		return;

	sav_get_util(&util, &max, s_cpu->cpu);

	raw_spin_lock(&s_policy->update_lock);

	s_cpu->util = util;
	s_cpu->max = max;
	s_cpu->flags = flags;

	sav_set_iowait_boost(s_cpu, time, flags);
	s_cpu->last_update = time;

	if (sav_should_update_freq(s_policy, time) &&
	    !(flags & SCHED_CPUFREQ_CONTINUE)) {
		next_f = sav_next_freq_shared(s_cpu, time);
		sav_update_commit(s_policy, time, next_f);
	}

	raw_spin_unlock(&s_policy->update_lock);
}

static void sav_work(struct kthread_work *work)
{
	struct sav_policy *s_policy = container_of(work, struct sav_policy, work);

	mutex_lock(&s_policy->work_lock);
	__cpufreq_driver_target(s_policy->policy, s_policy->next_freq,
				CPUFREQ_RELATION_L);
	mutex_unlock(&s_policy->work_lock);

	s_policy->work_in_progress = false;
}

static void sav_irq_work(struct irq_work *irq_work)
{
	struct sav_policy *s_policy =
		container_of(irq_work, struct sav_policy, irq_work);

	kthread_queue_work(&s_policy->worker, &s_policy->work);
}

/************************** sysfs interface ************************/

static ssize_t up_rate_limit_us_show(struct gov_attr_set *attr_set, char *buf)
{
	return sprintf(buf, "%u\n", to_sav_tunables(attr_set)->up_rate_limit_us);
}

static ssize_t up_rate_limit_us_store(struct gov_attr_set *attr_set,
				      const char *buf, size_t count)
{
	struct sav_tunables *tunables = to_sav_tunables(attr_set);
	struct sav_policy *s_policy;
	unsigned int val;

	if (kstrtouint(buf, 10, &val))
		return -EINVAL;

	tunables->up_rate_limit_us = val;
	list_for_each_entry(s_policy, &attr_set->policy_list, tunables_hook) {
		s_policy->up_rate_delay_ns = (s64)val * NSEC_PER_USEC;
		sav_update_min_rate_limit_ns(s_policy);
	}
	return count;
}

static ssize_t down_rate_limit_us_show(struct gov_attr_set *attr_set, char *buf)
{
	return sprintf(buf, "%u\n", to_sav_tunables(attr_set)->down_rate_limit_us);
}

static ssize_t down_rate_limit_us_store(struct gov_attr_set *attr_set,
					const char *buf, size_t count)
{
	struct sav_tunables *tunables = to_sav_tunables(attr_set);
	struct sav_policy *s_policy;
	unsigned int val;

	if (kstrtouint(buf, 10, &val))
		return -EINVAL;

	tunables->down_rate_limit_us = val;
	list_for_each_entry(s_policy, &attr_set->policy_list, tunables_hook) {
		s_policy->down_rate_delay_ns = (s64)val * NSEC_PER_USEC;
		sav_update_min_rate_limit_ns(s_policy);
	}
	return count;
}

static ssize_t soft_max_freq_show(struct gov_attr_set *attr_set, char *buf)
{
	return sprintf(buf, "%u\n", to_sav_tunables(attr_set)->soft_max_freq);
}

static ssize_t soft_max_freq_store(struct gov_attr_set *attr_set,
				   const char *buf, size_t count)
{
	struct sav_tunables *tunables = to_sav_tunables(attr_set);
	unsigned int val;

	if (kstrtouint(buf, 10, &val))
		return -EINVAL;

	WRITE_ONCE(tunables->soft_max_freq, val);
	return count;
}

static ssize_t overload_threshold_show(struct gov_attr_set *attr_set, char *buf)
{
	return sprintf(buf, "%u\n", to_sav_tunables(attr_set)->overload_threshold);
}

static ssize_t overload_threshold_store(struct gov_attr_set *attr_set,
					const char *buf, size_t count)
{
	struct sav_tunables *tunables = to_sav_tunables(attr_set);
	unsigned int val;

	if (kstrtouint(buf, 10, &val) || val < 50 || val > 100)
		return -EINVAL;

	WRITE_ONCE(tunables->overload_threshold, val);
	return count;
}

static ssize_t util_margin_show(struct gov_attr_set *attr_set, char *buf)
{
	return sprintf(buf, "%u\n", to_sav_tunables(attr_set)->util_margin);
}

static ssize_t util_margin_store(struct gov_attr_set *attr_set,
				 const char *buf, size_t count)
{
	struct sav_tunables *tunables = to_sav_tunables(attr_set);
	unsigned int val;

	if (kstrtouint(buf, 10, &val) || val < 80 || val > 160)
		return -EINVAL;

	WRITE_ONCE(tunables->util_margin, val);
	return count;
}

static ssize_t iowait_boost_enable_show(struct gov_attr_set *attr_set, char *buf)
{
	return sprintf(buf, "%u\n",
		       to_sav_tunables(attr_set)->iowait_boost_enable);
}

static ssize_t iowait_boost_enable_store(struct gov_attr_set *attr_set,
					 const char *buf, size_t count)
{
	struct sav_tunables *tunables = to_sav_tunables(attr_set);
	bool enable;

	if (kstrtobool(buf, &enable))
		return -EINVAL;

	WRITE_ONCE(tunables->iowait_boost_enable, enable);
	return count;
}

static struct governor_attr up_rate_limit_us = __ATTR_RW(up_rate_limit_us);
static struct governor_attr down_rate_limit_us = __ATTR_RW(down_rate_limit_us);
static struct governor_attr soft_max_freq = __ATTR_RW(soft_max_freq);
static struct governor_attr overload_threshold = __ATTR_RW(overload_threshold);
static struct governor_attr util_margin = __ATTR_RW(util_margin);
static struct governor_attr iowait_boost_enable = __ATTR_RW(iowait_boost_enable);

static struct attribute *sav_attributes[] = {
	&up_rate_limit_us.attr,
	&down_rate_limit_us.attr,
	&soft_max_freq.attr,
	&overload_threshold.attr,
	&util_margin.attr,
	&iowait_boost_enable.attr,
	NULL
};

static void sav_tunables_free(struct kobject *kobj)
{
	struct gov_attr_set *attr_set =
		container_of(kobj, struct gov_attr_set, kobj);

	kfree(to_sav_tunables(attr_set));
}

static struct kobj_type sav_tunables_ktype = {
	.default_attrs = sav_attributes,
	.sysfs_ops = &governor_sysfs_ops,
	.release = &sav_tunables_free,
};

/********************** cpufreq governor interface *********************/

static struct cpufreq_governor schedsave_gov;

static struct sav_policy *sav_policy_alloc(struct cpufreq_policy *policy)
{
	struct sav_policy *s_policy;

	s_policy = kzalloc(sizeof(*s_policy), GFP_KERNEL);
	if (!s_policy)
		return NULL;

	s_policy->policy = policy;
	raw_spin_lock_init(&s_policy->update_lock);
	return s_policy;
}

static int sav_kthread_create(struct sav_policy *s_policy)
{
	struct task_struct *thread;
	struct sched_param param = { .sched_priority = SAV_KTHREAD_PRIORITY };
	struct cpufreq_policy *policy = s_policy->policy;
	int ret;

	if (policy->fast_switch_enabled)
		return 0;

	kthread_init_work(&s_policy->work, sav_work);
	kthread_init_worker(&s_policy->worker);
	thread = kthread_create(kthread_worker_fn, &s_policy->worker,
				"savgov:%d",
				cpumask_first(policy->related_cpus));
	if (IS_ERR(thread))
		return PTR_ERR(thread);

	ret = sched_setscheduler_nocheck(thread, SCHED_FIFO, &param);
	if (ret) {
		kthread_stop(thread);
		return ret;
	}

	s_policy->thread = thread;
	if (!policy->dvfs_possible_from_any_cpu)
		kthread_bind_mask(thread, policy->related_cpus);

	init_irq_work(&s_policy->irq_work, sav_irq_work);
	mutex_init(&s_policy->work_lock);
	wake_up_process(thread);
	return 0;
}

static void sav_kthread_stop(struct sav_policy *s_policy)
{
	if (s_policy->policy->fast_switch_enabled)
		return;

	kthread_flush_worker(&s_policy->worker);
	kthread_stop(s_policy->thread);
	mutex_destroy(&s_policy->work_lock);
}

static struct sav_tunables *sav_tunables_alloc(struct sav_policy *s_policy)
{
	struct sav_tunables *tunables;

	tunables = kzalloc(sizeof(*tunables), GFP_KERNEL);
	if (tunables) {
		gov_attr_set_init(&tunables->attr_set, &s_policy->tunables_hook);
		if (!have_governor_per_policy())
			sav_global_tunables = tunables;
	}
	return tunables;
}

static void sav_tunables_save(struct cpufreq_policy *policy,
			      struct sav_tunables *tunables)
{
	int cpu;
	struct sav_tunables *cached = per_cpu(sav_cached_tunables, policy->cpu);

	if (!have_governor_per_policy())
		return;

	if (!cached) {
		cached = kzalloc(sizeof(*tunables), GFP_KERNEL);
		if (!cached)
			return;
		for_each_cpu(cpu, policy->related_cpus)
			per_cpu(sav_cached_tunables, cpu) = cached;
	}

	cached->up_rate_limit_us = tunables->up_rate_limit_us;
	cached->down_rate_limit_us = tunables->down_rate_limit_us;
	cached->soft_max_freq = tunables->soft_max_freq;
	cached->overload_threshold = tunables->overload_threshold;
	cached->util_margin = tunables->util_margin;
	cached->iowait_boost_enable = tunables->iowait_boost_enable;
}

static void sav_tunables_restore(struct cpufreq_policy *policy)
{
	struct sav_policy *s_policy = policy->governor_data;
	struct sav_tunables *tunables = s_policy->tunables;
	struct sav_tunables *cached = per_cpu(sav_cached_tunables, policy->cpu);

	if (!cached)
		return;

	tunables->up_rate_limit_us = cached->up_rate_limit_us;
	tunables->down_rate_limit_us = cached->down_rate_limit_us;
	tunables->soft_max_freq = cached->soft_max_freq;
	tunables->overload_threshold = cached->overload_threshold;
	tunables->util_margin = cached->util_margin;
	tunables->iowait_boost_enable = cached->iowait_boost_enable;
}

static int sav_init(struct cpufreq_policy *policy)
{
	struct sav_policy *s_policy;
	struct sav_tunables *tunables;
	unsigned int def_soft_max;
	int ret = 0;

	if (policy->governor_data)
		return -EBUSY;

	cpufreq_enable_fast_switch(policy);

	s_policy = sav_policy_alloc(policy);
	if (!s_policy) {
		ret = -ENOMEM;
		goto disable_fast_switch;
	}

	ret = sav_kthread_create(s_policy);
	if (ret)
		goto free_s_policy;

	mutex_lock(&sav_global_tunables_lock);

	if (sav_global_tunables) {
		if (WARN_ON(have_governor_per_policy())) {
			ret = -EINVAL;
			goto stop_kthread;
		}
		policy->governor_data = s_policy;
		s_policy->tunables = sav_global_tunables;
		gov_attr_set_get(&sav_global_tunables->attr_set,
				 &s_policy->tunables_hook);
		goto out;
	}

	tunables = sav_tunables_alloc(s_policy);
	if (!tunables) {
		ret = -ENOMEM;
		goto stop_kthread;
	}

	def_soft_max = cpufreq_driver_resolve_freq(policy,
			(policy->cpuinfo.max_freq * 65) / 100);
	tunables->up_rate_limit_us = SAV_DEFAULT_UP_RATE_US;
	tunables->down_rate_limit_us = SAV_DEFAULT_DOWN_RATE_US;
	tunables->soft_max_freq = def_soft_max;
	tunables->overload_threshold = SAV_DEFAULT_OVERLOAD_THRESH;
	tunables->util_margin = SAV_DEFAULT_UTIL_MARGIN;
	tunables->iowait_boost_enable = false;

	policy->governor_data = s_policy;
	s_policy->tunables = tunables;
	sav_stale_ns = sched_ravg_window + (sched_ravg_window >> 3);

	sav_tunables_restore(policy);

	ret = kobject_init_and_add(&tunables->attr_set.kobj,
				   &sav_tunables_ktype,
				   get_governor_parent_kobj(policy), "%s",
				   schedsave_gov.name);
	if (ret)
		goto fail;

out:
	mutex_unlock(&sav_global_tunables_lock);
	return 0;

fail:
	kobject_put(&tunables->attr_set.kobj);
	policy->governor_data = NULL;
	if (!have_governor_per_policy())
		sav_global_tunables = NULL;
stop_kthread:
	sav_kthread_stop(s_policy);
	mutex_unlock(&sav_global_tunables_lock);
free_s_policy:
	kfree(s_policy);
disable_fast_switch:
	cpufreq_disable_fast_switch(policy);
	pr_err("initialization failed (error %d)\n", ret);
	return ret;
}

static void sav_exit(struct cpufreq_policy *policy)
{
	struct sav_policy *s_policy = policy->governor_data;
	struct sav_tunables *tunables = s_policy->tunables;
	unsigned int count;

	mutex_lock(&sav_global_tunables_lock);
	count = gov_attr_set_put(&tunables->attr_set, &s_policy->tunables_hook);
	policy->governor_data = NULL;
	if (!count) {
		sav_tunables_save(policy, tunables);
		if (!have_governor_per_policy())
			sav_global_tunables = NULL;
	}
	mutex_unlock(&sav_global_tunables_lock);

	sav_kthread_stop(s_policy);
	kfree(s_policy);
	cpufreq_disable_fast_switch(policy);
}

static int sav_start(struct cpufreq_policy *policy)
{
	struct sav_policy *s_policy = policy->governor_data;
	unsigned int cpu;

	mutex_lock(&s_policy->tunables->attr_set.update_lock);
	s_policy->up_rate_delay_ns =
		(s64)s_policy->tunables->up_rate_limit_us * NSEC_PER_USEC;
	s_policy->down_rate_delay_ns =
		(s64)s_policy->tunables->down_rate_limit_us * NSEC_PER_USEC;
	sav_update_min_rate_limit_ns(s_policy);
	mutex_unlock(&s_policy->tunables->attr_set.update_lock);

	s_policy->last_freq_update_time = 0;
	s_policy->next_freq = UINT_MAX;
	s_policy->work_in_progress = false;
	s_policy->need_freq_update = false;
	s_policy->cached_raw_freq = 0;
	s_policy->prev_cached_raw_freq = 0;

	for_each_cpu(cpu, policy->cpus) {
		struct sav_cpu *s_cpu = &per_cpu(sav_cpu, cpu);

		memset(s_cpu, 0, sizeof(*s_cpu));
		s_cpu->cpu = cpu;
		s_cpu->s_policy = s_policy;
		s_cpu->iowait_boost_max = policy->cpuinfo.max_freq;
	}

	for_each_cpu(cpu, policy->cpus) {
		struct sav_cpu *s_cpu = &per_cpu(sav_cpu, cpu);

		cpufreq_add_update_util_hook(cpu, &s_cpu->update_util,
					     policy_is_shared(policy) ?
							sav_update_shared :
							sav_update_single);
	}
	return 0;
}

static void sav_stop(struct cpufreq_policy *policy)
{
	struct sav_policy *s_policy = policy->governor_data;
	unsigned int cpu;

	for_each_cpu(cpu, policy->cpus)
		cpufreq_remove_update_util_hook(cpu);

	synchronize_sched();

	if (!policy->fast_switch_enabled) {
		irq_work_sync(&s_policy->irq_work);
		kthread_cancel_work_sync(&s_policy->work);
	}
}

static void sav_limits(struct cpufreq_policy *policy)
{
	struct sav_policy *s_policy = policy->governor_data;
	unsigned long flags;
	unsigned int ret;
	int cpu;

	if (!policy->fast_switch_enabled) {
		mutex_lock(&s_policy->work_lock);
		cpufreq_policy_apply_limits(policy);
		mutex_unlock(&s_policy->work_lock);
	} else {
		raw_spin_lock_irqsave(&s_policy->update_lock, flags);
		ret = cpufreq_policy_apply_limits_fast(policy);
		if (ret && policy->cur != ret) {
			policy->cur = ret;
			for_each_cpu(cpu, policy->cpus)
				trace_cpu_frequency(ret, cpu);
		}
		raw_spin_unlock_irqrestore(&s_policy->update_lock, flags);
	}

	s_policy->need_freq_update = true;
}

static struct cpufreq_governor schedsave_gov = {
	.name = "schedsave",
	.owner = THIS_MODULE,
	.dynamic_switching = true,
	.init = sav_init,
	.exit = sav_exit,
	.start = sav_start,
	.stop = sav_stop,
	.limits = sav_limits,
};

static int __init sav_register(void)
{
	return cpufreq_register_governor(&schedsave_gov);
}
core_initcall(sav_register);
