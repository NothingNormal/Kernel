// SPDX-License-Identifier: GPL-2.0
/*
 * kernel/sched/obsidian_ai.c
 *
 * Obsidian AI Engine — Real-time In-Kernel Hardware Telemetry Extractor &
 * Fixed-Point (Q10) Micro-Classifier with sysfs_notify bridge for Obsidian Studio.
 *
 * Features:
 *  - Zero floating-point usage (pure integer Q10 fixed-point arithmetic, <10us)
 *  - Zero deep-sleep power drain (auto-pauses via msm_drm_register_client on screen OFF)
 *  - Direct lock-free hooks from KGSL Adreno GPU & hardware input touch stream
 *  - Live PELT/RT utilization, CPUFreq ratios, PSI stalls, SoC/Battery thermal + slope (dT/dt)
 *  - Bi-directional sysfs ABI under /sys/kernel/obsidian_ai/ with online weight tuning
 */

#define pr_fmt(fmt) "obsidian_ai: " fmt

#include <linux/atomic.h>
#include <linux/cpufreq.h>
#include <linux/init.h>
#include <linux/input.h>
#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/kobject.h>
#include <linux/ktime.h>
#include <linux/module.h>
#include <linux/msm_drm_notify.h>
#include <linux/mutex.h>
#include <linux/obsidian_ai.h>
#include <linux/psi.h>
#include <linux/sched/loadavg.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/sysfs.h>
#include <linux/thermal.h>
#include <linux/workqueue.h>

#include "sched.h"

enum obsidian_ai_class {
	OAI_IDLE_BATTERY = 0,
	OAI_DAILY_SMOOTH = 1,
	OAI_MEDIA = 2,
	OAI_HEAVY_COMPUTE = 3,
	OAI_GAMING = 4,
	OAI_THERMAL_GUARD = 5,
	OAI_NR_CLASSES = 6,
};

static const char *const oai_class_names[OAI_NR_CLASSES] = {
	"idle_battery",
	"daily_smooth",
	"media",
	"heavy_compute",
	"gaming",
	"thermal_guard",
};

struct oai_features {
	unsigned int little_load;      /* 0..100 */
	unsigned int big_load;         /* 0..100 */
	unsigned int little_freq_pct;  /* 0..100 */
	unsigned int big_freq_pct;     /* 0..100 */
	unsigned int rt_ratio;         /* 0..100 */
	unsigned int gpu_busy;         /* 0..100 */
	unsigned int gpu_mhz;          /* MHz */
	unsigned int psi_cpu;          /* 0..100 */
	unsigned int psi_mem;          /* 0..100 */
	unsigned int psi_io;           /* 0..100 */
	int temp_soc_mc;               /* skin/chassis temp in millidegree C */
	int temp_cpu_mc;               /* CPU die temp in millidegree C */
	int temp_gpu_mc;               /* GPU die temp in millidegree C */
	int temp_bat_mc;               /* battery temp in millidegree C */
	int temp_slope_d10;            /* tenths of degC per minute */
	unsigned int touch_rate;       /* touch events/sec */
	bool screen_on;
};

struct oai_state {
	struct kobject *kobj;
	struct delayed_work work;
	struct mutex lock;

	/* Configuration */
	bool enabled;
	unsigned int mode;             /* 0=off, 1=advisory, 2=auto, 3=hybrid */
	unsigned int sample_interval_ms;
	unsigned int hysteresis_ms;
	int override_class;            /* -1=auto, 0..5=locked */
	int class_bias[OAI_NR_CLASSES];/* online-calibrated Q10 biases (-500..500) */

	/* Lock-free live feeds */
	atomic_t gpu_busy_pct;
	atomic_t gpu_freq_mhz;
	atomic64_t gpu_last_ns;
	atomic_t touch_events;
	atomic_t screen_on;

	/* Thermal probes & slope tracking */
	struct thermal_zone_device *tz_soc;
	struct thermal_zone_device *tz_cpu;
	struct thermal_zone_device *tz_gpu;
	struct thermal_zone_device *tz_bat;
	int prev_soc_mc;
	u64 prev_temp_ns;
	u64 last_thermal_ns;

	/* Current features & inference output */
	struct oai_features feat;
	int active_class;
	int candidate_class;
	u64 candidate_since_ns;
	unsigned int confidence;
	unsigned int class_scores[OAI_NR_CLASSES];
	unsigned int last_inference_us;
	u64 seq;

	/* Telemetry stats */
	u64 total_inferences;
	u64 total_transitions;
	u64 total_inference_us;
	u64 last_sample_ns;
	u64 class_time_ms[OAI_NR_CLASSES];

	/* Notifiers & input */
	struct notifier_block drm_nb;
	struct input_handler input_handler;
	bool input_registered;
};

static struct oai_state *g_oai;

void obsidian_ai_report_gpu(unsigned int busy_pct, unsigned int freq_mhz)
{
	struct oai_state *ai = READ_ONCE(g_oai);

	if (unlikely(!ai))
		return;
	if (busy_pct > 100)
		busy_pct = 100;
	atomic_set(&ai->gpu_busy_pct, (int)busy_pct);
	atomic_set(&ai->gpu_freq_mhz, (int)freq_mhz);
	atomic64_set(&ai->gpu_last_ns, ktime_get_ns());
}
EXPORT_SYMBOL_GPL(obsidian_ai_report_gpu);

static void oai_probe_thermal_zones(struct oai_state *ai)
{
	/* Chassis / skin comfort sensors first (accurate 30-46C envelope) */
	static const char *const skin_names[] = {
		"quiet-therm-usr", "sdm-skin-therm-usr", "chg-skin-therm-usr",
		"quiet-therm-adc", "xo-therm-adc",
	};
	static const char *const cpu_names[] = {
		"cpu-1-0-usr", "cpu-1-1-usr", "cpu-0-0-usr", "cpuss-0-usr",
	};
	static const char *const gpu_names[] = {
		"gpuss-0-usr", "gpuss-1-usr", "gpuss-max-step",
	};
	int i;

	if (!ai->tz_soc) {
		for (i = 0; i < ARRAY_SIZE(skin_names); i++) {
			struct thermal_zone_device *tz =
				thermal_zone_get_zone_by_name(skin_names[i]);
			if (!IS_ERR_OR_NULL(tz)) {
				ai->tz_soc = tz;
				break;
			}
		}
	}
	if (!ai->tz_cpu) {
		for (i = 0; i < ARRAY_SIZE(cpu_names); i++) {
			struct thermal_zone_device *tz =
				thermal_zone_get_zone_by_name(cpu_names[i]);
			if (!IS_ERR_OR_NULL(tz)) {
				ai->tz_cpu = tz;
				break;
			}
		}
	}
	if (!ai->tz_gpu) {
		for (i = 0; i < ARRAY_SIZE(gpu_names); i++) {
			struct thermal_zone_device *tz =
				thermal_zone_get_zone_by_name(gpu_names[i]);
			if (!IS_ERR_OR_NULL(tz)) {
				ai->tz_gpu = tz;
				break;
			}
		}
	}
	if (!ai->tz_bat) {
		struct thermal_zone_device *tz =
			thermal_zone_get_zone_by_name("battery");
		if (!IS_ERR_OR_NULL(tz))
			ai->tz_bat = tz;
	}
}

static void oai_sample_features(struct oai_state *ai, u64 now_ns)
{
	struct oai_features *f = &ai->feat;
	unsigned int cpu;
	unsigned long l_util = 0, l_cap = 0, b_util = 0, b_cap = 0;
	unsigned long rt_sum = 0, cap_sum = 0;
	unsigned int l_cur = 0, l_max = 1, b_cur = 0, b_max = 1;
	u64 dt_ms, gpu_age_ns;
	int touch_cnt, temp_mc = 0;

	for_each_online_cpu(cpu) {
		unsigned long u = cpu_util(cpu);
		unsigned long cap = max_t(unsigned long, capacity_orig_of(cpu), 1UL);
		unsigned long rtu = cpu_util_rt(cpu);

		rt_sum += rtu;
		cap_sum += cap;
		if (cpu < 6) {
			l_util += u;
			l_cap += cap;
		} else {
			b_util += u;
			b_cap += cap;
		}
	}

	f->little_load = l_cap ? min_t(unsigned int, 100U,
				       (unsigned int)((l_util * 100UL) / l_cap)) : 0;
	f->big_load = b_cap ? min_t(unsigned int, 100U,
				    (unsigned int)((b_util * 100UL) / b_cap)) : 0;
	f->rt_ratio = cap_sum ? min_t(unsigned int, 100U,
				      (unsigned int)((rt_sum * 100UL) / cap_sum)) : 0;

	l_cur = cpufreq_quick_get(0);
	l_max = max_t(unsigned int, cpufreq_quick_get_max(0), 1U);
	f->little_freq_pct = min_t(unsigned int, 100U, (l_cur * 100U) / l_max);

	if (cpu_online(6)) {
		b_cur = cpufreq_quick_get(6);
		b_max = max_t(unsigned int, cpufreq_quick_get_max(6), 1U);
		f->big_freq_pct = min_t(unsigned int, 100U, (b_cur * 100U) / b_max);
	} else {
		f->big_freq_pct = 0;
	}

	/* Stale GPU reports (> 2s old) decay back to 0 */
	gpu_age_ns = now_ns - (u64)atomic64_read(&ai->gpu_last_ns);
	if (gpu_age_ns < 2000000000ULL) {
		f->gpu_busy = (unsigned int)atomic_read(&ai->gpu_busy_pct);
		f->gpu_mhz = (unsigned int)atomic_read(&ai->gpu_freq_mhz);
	} else {
		f->gpu_busy = 0;
		f->gpu_mhz = 0;
	}

#ifdef CONFIG_PSI
	f->psi_cpu = min_t(unsigned int, 100U,
			   (unsigned int)((psi_system.avg[PSI_CPU_SOME][0] * 100UL) >> FSHIFT));
	f->psi_mem = min_t(unsigned int, 100U,
			   (unsigned int)((psi_system.avg[PSI_MEM_SOME][0] * 100UL) >> FSHIFT));
	f->psi_io = min_t(unsigned int, 100U,
			  (unsigned int)((psi_system.avg[PSI_IO_SOME][0] * 100UL) >> FSHIFT));
#else
	f->psi_cpu = 0;
	f->psi_mem = 0;
	f->psi_io = 0;
#endif

	/*
	 * Chassis/battery thermal mass changes over seconds, not sub-second ticks.
	 * Throttle the 4 thermal-zone reads (SPMI ADC5 + QG + TSENS) to >= 3s so
	 * continuous screen-on classification doesn't wake PMIC/SPMI twice a second.
	 */
	if (!ai->last_thermal_ns || now_ns - ai->last_thermal_ns >= 3000000000ULL) {
		oai_probe_thermal_zones(ai);
		if (ai->tz_soc && thermal_zone_get_temp(ai->tz_soc, &temp_mc) == 0) {
			if (ai->prev_temp_ns && now_ns > ai->prev_temp_ns) {
				u64 dt_temp_ms = (now_ns - ai->prev_temp_ns) / 1000000ULL;

				if (dt_temp_ms >= 2000ULL) {
					s64 dmc = (s64)temp_mc - (s64)ai->prev_soc_mc;
					/* dmc (mC) over dt_temp_ms -> tenths of C per min */
					s64 slope = div64_s64(dmc * 600LL, (s64)dt_temp_ms);

					f->temp_slope_d10 = clamp_t(int, (int)slope, -200, 200);
					ai->prev_soc_mc = temp_mc;
					ai->prev_temp_ns = now_ns;
				}
			} else {
				ai->prev_soc_mc = temp_mc;
				ai->prev_temp_ns = now_ns;
			}
			f->temp_soc_mc = temp_mc;
		}
		if (ai->tz_bat && thermal_zone_get_temp(ai->tz_bat, &temp_mc) == 0)
			f->temp_bat_mc = temp_mc;
		if (ai->tz_cpu && thermal_zone_get_temp(ai->tz_cpu, &temp_mc) == 0)
			f->temp_cpu_mc = temp_mc;
		if (ai->tz_gpu && thermal_zone_get_temp(ai->tz_gpu, &temp_mc) == 0)
			f->temp_gpu_mc = temp_mc;
		ai->last_thermal_ns = now_ns;
	}

	dt_ms = ai->last_sample_ns ? ((now_ns - ai->last_sample_ns) / 1000000ULL) :
				     ai->sample_interval_ms;
	if (dt_ms < 100ULL)
		dt_ms = 100ULL;
	touch_cnt = atomic_xchg(&ai->touch_events, 0);
	f->touch_rate = (unsigned int)((touch_cnt * 1000ULL) / dt_ms);
	f->screen_on = atomic_read(&ai->screen_on) != 0;
}

/*
 * Fast Q10 Fixed-Point Classifier (< 10 us, zero FPU).
 * Computes class logits from the 12 hardware features + online Q10 biases,
 * maps logits into normalized 0..100 probability-like scores, and applies hysteresis.
 */
static void oai_classify(struct oai_state *ai, u64 now_ns)
{
	struct oai_features *f = &ai->feat;
	s64 logits[OAI_NR_CLASSES];
	s64 max_logit, sum_exp = 0;
	u64 t0 = ktime_get_ns();
	int i, best = OAI_DAILY_SMOOTH;
	int soc_c = f->temp_soc_mc / 1000;
	int cpu_c = f->temp_cpu_mc / 1000;
	int bat_c = f->temp_bat_mc / 1000;
	int touch_clamped = min_t(int, (int)f->touch_rate, 60);
	bool notify_change = false;

	/* 0. IDLE / BATTERY SAVER */
	logits[OAI_IDLE_BATTERY] = 360
		- (s64)f->little_load * 5
		- (s64)f->big_load * 6
		- (s64)f->gpu_busy * 6
		- (s64)touch_clamped * 8
		+ (!f->screen_on ? 500 : 0);

	/* 1. DAILY SMOOTH */
	logits[OAI_DAILY_SMOOTH] = 280
		+ (s64)min_t(unsigned int, f->little_load, 45U) * 3
		+ (s64)min_t(int, touch_clamped, 15) * 6
		- (s64)(f->gpu_busy > 45 ? (f->gpu_busy - 45) * 6 : 0)
		- (s64)(f->big_load > 65 ? (f->big_load - 65) * 5 : 0);

	/* 2. MEDIA / STREAMING (moderate GPU, low BIG CPU, low touch) */
	logits[OAI_MEDIA] = 140
		+ (s64)(f->gpu_busy >= 15 && f->gpu_busy <= 55 ? 240 : 0)
		+ (s64)(touch_clamped <= 3 && f->screen_on ? 160 : -120)
		- (s64)(f->big_load > 55 ? (f->big_load - 55) * 5 : 0);

	/* 3. HEAVY COMPUTE / DEV BUILD (high CPU both clusters, low/mod GPU, IO/PSI) */
	logits[OAI_HEAVY_COMPUTE] = -60
		+ (s64)f->big_load * 6
		+ (s64)f->little_load * 5
		+ (s64)f->psi_cpu * 4
		+ (s64)f->psi_io * 3
		- (s64)(f->gpu_busy > 45 ? (f->gpu_busy - 45) * 7 : 0);

	/* 4. GAMING (high GPU + high CPU + active touch or high GPU clock) */
	logits[OAI_GAMING] = -140
		+ (s64)f->gpu_busy * 8
		+ (s64)f->big_load * 4
		+ (s64)f->little_load * 2
		+ (s64)min_t(int, touch_clamped, 30) * 6
		+ (s64)(f->gpu_mhz >= 450 ? 140 : 0)
		+ (s64)f->rt_ratio * 2;

	/* 5. PREDICTIVE THERMAL GUARD (real skin/battery/die heat or rapid rise while warm) */
	logits[OAI_THERMAL_GUARD] = -380
		+ (s64)(soc_c > 45 ? (soc_c - 45) * 80 : 0)
		+ (s64)(bat_c > 42 ? (bat_c - 42) * 100 : 0)
		+ (s64)(cpu_c > 76 ? (cpu_c - 76) * 60 : 0)
		+ (s64)((soc_c > 40 || bat_c > 39) && f->temp_slope_d10 > 20 ?
			(f->temp_slope_d10 - 20) * 20 : 0);

	for (i = 0; i < OAI_NR_CLASSES; i++)
		logits[i] += ai->class_bias[i];

	max_logit = logits[0];
	best = 0;
	for (i = 1; i < OAI_NR_CLASSES; i++) {
		if (logits[i] > max_logit) {
			max_logit = logits[i];
			best = i;
		}
	}

	/* Piecewise-linear softmax approximation over positive shifted logits */
	for (i = 0; i < OAI_NR_CLASSES; i++) {
		s64 d = logits[i] - max_logit; /* <= 0 */
		s64 w;

		if (d <= -600)
			w = 4;
		else if (d <= -300)
			w = 40 + ((d + 600) * 160) / 300;
		else
			w = 200 + ((d + 300) * 800) / 300;
		logits[i] = max_t(s64, w, 1);
		sum_exp += logits[i];
	}

	for (i = 0; i < OAI_NR_CLASSES; i++)
		ai->class_scores[i] = (unsigned int)div64_s64(logits[i] * 100LL, sum_exp);

	if (ai->override_class >= 0 && ai->override_class < OAI_NR_CLASSES) {
		best = ai->override_class;
		ai->confidence = 100;
	} else {
		ai->confidence = ai->class_scores[best];
	}

	/* Hysteresis filter to avoid rapid class oscillation */
	if (best != ai->active_class) {
		if (best != ai->candidate_class) {
			ai->candidate_class = best;
			ai->candidate_since_ns = now_ns;
		} else {
			u64 held_ms = (now_ns - ai->candidate_since_ns) / 1000000ULL;
			/* Thermal guard escalates quickly; normal shifts honor hysteresis_ms */
			u64 req_ms = (best == OAI_THERMAL_GUARD) ?
				min_t(u64, ai->hysteresis_ms, 1000ULL) :
				(u64)ai->hysteresis_ms;

			if (held_ms >= req_ms || ai->override_class >= 0) {
				ai->active_class = best;
				ai->total_transitions++;
				ai->seq++;
				notify_change = true;
			}
		}
	} else {
		ai->candidate_class = best;
		ai->candidate_since_ns = now_ns;
	}

	ai->last_inference_us = (unsigned int)((ktime_get_ns() - t0) / 1000ULL);
	ai->total_inferences++;
	ai->total_inference_us += ai->last_inference_us;

	if (notify_change && ai->kobj)
		sysfs_notify(ai->kobj, NULL, "state");
}

static void oai_work_fn(struct work_struct *work)
{
	struct oai_state *ai = container_of(to_delayed_work(work),
					    struct oai_state, work);
	u64 now_ns = ktime_get_ns();
	unsigned int next_ms = 500;

	mutex_lock(&ai->lock);
	if (ai->enabled && ai->mode != 0 && atomic_read(&ai->screen_on)) {
		if (ai->last_sample_ns && now_ns > ai->last_sample_ns) {
			u64 dt_ms = min_t(u64, (now_ns - ai->last_sample_ns) / 1000000ULL, 10000ULL);
			ai->class_time_ms[ai->active_class] += dt_ms;
		}
		oai_sample_features(ai, now_ns);
		oai_classify(ai, now_ns);
		ai->last_sample_ns = now_ns;
		next_ms = ai->sample_interval_ms;
		queue_delayed_work(system_power_efficient_wq, &ai->work,
				   msecs_to_jiffies(next_ms));
	}
	mutex_unlock(&ai->lock);
}

/* Display power hook: zero timers during screen-off deep sleep */
static int oai_drm_notifier_cb(struct notifier_block *nb,
			       unsigned long event, void *data)
{
	struct oai_state *ai = container_of(nb, struct oai_state, drm_nb);
	struct msm_drm_notifier *evdata = data;
	int blank;

	if (!evdata || !evdata->data || event != MSM_DRM_EVENT_BLANK)
		return 0;

	blank = *(int *)evdata->data;
	if (blank == MSM_DRM_BLANK_POWERDOWN) {
		atomic_set(&ai->screen_on, 0);
		cancel_delayed_work(&ai->work);
	} else if (blank == MSM_DRM_BLANK_UNBLANK) {
		atomic_set(&ai->screen_on, 1);
		if (READ_ONCE(ai->enabled) && READ_ONCE(ai->mode) != 0) {
			queue_delayed_work(system_power_efficient_wq, &ai->work,
					   msecs_to_jiffies(250));
		}
	}
	return 0;
}

/* Lightweight hardware touch counter */
static void oai_input_event(struct input_handle *handle, unsigned int type,
			    unsigned int code, int value)
{
	struct oai_state *ai = READ_ONCE(g_oai);

	if (ai && type == EV_ABS && (code == ABS_MT_POSITION_X || code == ABS_MT_TRACKING_ID))
		atomic_inc(&ai->touch_events);
}

static int oai_input_connect(struct input_handler *handler,
			     struct input_dev *dev,
			     const struct input_device_id *id)
{
	struct input_handle *handle;
	int err;

	handle = kzalloc(sizeof(*handle), GFP_KERNEL);
	if (!handle)
		return -ENOMEM;

	handle->dev = dev;
	handle->handler = handler;
	handle->name = "obsidian_ai_touch";

	err = input_register_handle(handle);
	if (err)
		goto err_free;

	err = input_open_device(handle);
	if (err)
		goto err_unreg;

	return 0;

err_unreg:
	input_unregister_handle(handle);
err_free:
	kfree(handle);
	return err;
}

static void oai_input_disconnect(struct input_handle *handle)
{
	input_close_device(handle);
	input_unregister_handle(handle);
	kfree(handle);
}

static const struct input_device_id oai_input_ids[] = {
	{
		.flags = INPUT_DEVICE_ID_MATCH_EVBIT | INPUT_DEVICE_ID_MATCH_ABSBIT,
		.evbit = { BIT_MASK(EV_ABS) },
		.absbit = { [BIT_WORD(ABS_MT_POSITION_X)] = BIT_MASK(ABS_MT_POSITION_X) },
	},
	{ },
};

/* --- Sysfs Interface (/sys/kernel/obsidian_ai/) --- */

static ssize_t enabled_show(struct kobject *kobj, struct kobj_attribute *attr, char *buf)
{
	return scnprintf(buf, PAGE_SIZE, "%u\n", g_oai->enabled ? 1 : 0);
}

static ssize_t enabled_store(struct kobject *kobj, struct kobj_attribute *attr,
			     const char *buf, size_t count)
{
	unsigned int val;

	if (kstrtouint(buf, 0, &val))
		return -EINVAL;

	mutex_lock(&g_oai->lock);
	g_oai->enabled = !!val;
	if (g_oai->enabled && g_oai->mode != 0 && atomic_read(&g_oai->screen_on)) {
		g_oai->last_sample_ns = ktime_get_ns();
		queue_delayed_work(system_power_efficient_wq, &g_oai->work,
				   msecs_to_jiffies(200));
	} else {
		cancel_delayed_work(&g_oai->work);
	}
	mutex_unlock(&g_oai->lock);
	return count;
}

static ssize_t mode_show(struct kobject *kobj, struct kobj_attribute *attr, char *buf)
{
	return scnprintf(buf, PAGE_SIZE, "%u\n", g_oai->mode);
}

static ssize_t mode_store(struct kobject *kobj, struct kobj_attribute *attr,
			  const char *buf, size_t count)
{
	unsigned int val;

	if (kstrtouint(buf, 0, &val) || val > 3)
		return -EINVAL;

	mutex_lock(&g_oai->lock);
	g_oai->mode = val;
	if (g_oai->enabled && g_oai->mode != 0 && atomic_read(&g_oai->screen_on)) {
		g_oai->last_sample_ns = ktime_get_ns();
		queue_delayed_work(system_power_efficient_wq, &g_oai->work,
				   msecs_to_jiffies(200));
	} else {
		cancel_delayed_work(&g_oai->work);
	}
	mutex_unlock(&g_oai->lock);
	return count;
}

static ssize_t sample_interval_ms_show(struct kobject *kobj,
				       struct kobj_attribute *attr, char *buf)
{
	return scnprintf(buf, PAGE_SIZE, "%u\n", g_oai->sample_interval_ms);
}

static ssize_t sample_interval_ms_store(struct kobject *kobj,
					struct kobj_attribute *attr,
					const char *buf, size_t count)
{
	unsigned int val;

	if (kstrtouint(buf, 0, &val))
		return -EINVAL;

	mutex_lock(&g_oai->lock);
	g_oai->sample_interval_ms = clamp(val, 250U, 5000U);
	mutex_unlock(&g_oai->lock);
	return count;
}

static ssize_t hysteresis_ms_show(struct kobject *kobj,
				  struct kobj_attribute *attr, char *buf)
{
	return scnprintf(buf, PAGE_SIZE, "%u\n", g_oai->hysteresis_ms);
}

static ssize_t hysteresis_ms_store(struct kobject *kobj,
				   struct kobj_attribute *attr,
				   const char *buf, size_t count)
{
	unsigned int val;

	if (kstrtouint(buf, 0, &val))
		return -EINVAL;

	mutex_lock(&g_oai->lock);
	g_oai->hysteresis_ms = clamp(val, 500U, 30000U);
	mutex_unlock(&g_oai->lock);
	return count;
}

static ssize_t override_class_show(struct kobject *kobj,
				   struct kobj_attribute *attr, char *buf)
{
	return scnprintf(buf, PAGE_SIZE, "%d\n", g_oai->override_class);
}

static ssize_t override_class_store(struct kobject *kobj,
				    struct kobj_attribute *attr,
				    const char *buf, size_t count)
{
	int val;

	if (kstrtoint(buf, 0, &val) || val < -1 || val >= OAI_NR_CLASSES)
		return -EINVAL;

	mutex_lock(&g_oai->lock);
	g_oai->override_class = val;
	mutex_unlock(&g_oai->lock);
	return count;
}

static ssize_t weights_show(struct kobject *kobj, struct kobj_attribute *attr, char *buf)
{
	ssize_t len;

	mutex_lock(&g_oai->lock);
	len = scnprintf(buf, PAGE_SIZE, "%d %d %d %d %d %d\n",
			g_oai->class_bias[0], g_oai->class_bias[1],
			g_oai->class_bias[2], g_oai->class_bias[3],
			g_oai->class_bias[4], g_oai->class_bias[5]);
	mutex_unlock(&g_oai->lock);
	return len;
}

static ssize_t weights_store(struct kobject *kobj, struct kobj_attribute *attr,
			     const char *buf, size_t count)
{
	int w[OAI_NR_CLASSES];
	int n, i;

	n = sscanf(buf, "%d %d %d %d %d %d", &w[0], &w[1], &w[2], &w[3], &w[4], &w[5]);
	if (n != OAI_NR_CLASSES)
		return -EINVAL;

	mutex_lock(&g_oai->lock);
	for (i = 0; i < OAI_NR_CLASSES; i++)
		g_oai->class_bias[i] = clamp(w[i], -500, 500);
	mutex_unlock(&g_oai->lock);
	return count;
}

static ssize_t features_show(struct kobject *kobj, struct kobj_attribute *attr, char *buf)
{
	struct oai_features f;

	mutex_lock(&g_oai->lock);
	f = g_oai->feat;
	mutex_unlock(&g_oai->lock);

	return scnprintf(buf, PAGE_SIZE,
		"little_load=%u\nbig_load=%u\nlittle_freq_pct=%u\nbig_freq_pct=%u\n"
		"rt_ratio=%u\ngpu_busy=%u\ngpu_mhz=%u\npsi_cpu=%u\npsi_mem=%u\n"
		"psi_io=%u\ntemp_soc_mc=%d\ntemp_cpu_mc=%d\ntemp_gpu_mc=%d\n"
		"temp_bat_mc=%d\ntemp_slope_d10=%d\ntouch_rate=%u\nscreen_on=%u\n",
		f.little_load, f.big_load, f.little_freq_pct, f.big_freq_pct,
		f.rt_ratio, f.gpu_busy, f.gpu_mhz, f.psi_cpu, f.psi_mem,
		f.psi_io, f.temp_soc_mc, f.temp_cpu_mc, f.temp_gpu_mc,
		f.temp_bat_mc, f.temp_slope_d10, f.touch_rate,
		f.screen_on ? 1 : 0);
}

static ssize_t state_show(struct kobject *kobj, struct kobj_attribute *attr, char *buf)
{
	ssize_t len;

	mutex_lock(&g_oai->lock);
	len = scnprintf(buf, PAGE_SIZE,
		"class_id=%d\nclass_name=%s\nconfidence=%u\n"
		"s_idle=%u\ns_daily=%u\ns_media=%u\ns_compute=%u\ns_gaming=%u\ns_thermal=%u\n"
		"inference_us=%u\nseq=%llu\n",
		g_oai->active_class, oai_class_names[g_oai->active_class],
		g_oai->confidence,
		g_oai->class_scores[0], g_oai->class_scores[1],
		g_oai->class_scores[2], g_oai->class_scores[3],
		g_oai->class_scores[4], g_oai->class_scores[5],
		g_oai->last_inference_us, g_oai->seq);
	mutex_unlock(&g_oai->lock);
	return len;
}

static ssize_t stats_show(struct kobject *kobj, struct kobj_attribute *attr, char *buf)
{
	u64 avg_us = 0;
	ssize_t len;

	mutex_lock(&g_oai->lock);
	if (g_oai->total_inferences)
		avg_us = div64_u64(g_oai->total_inference_us, g_oai->total_inferences);
	len = scnprintf(buf, PAGE_SIZE,
		"inferences=%llu\ntransitions=%llu\navg_us=%llu\n"
		"time_idle_ms=%llu\ntime_daily_ms=%llu\ntime_media_ms=%llu\n"
		"time_compute_ms=%llu\ntime_gaming_ms=%llu\ntime_thermal_ms=%llu\n",
		g_oai->total_inferences, g_oai->total_transitions, avg_us,
		g_oai->class_time_ms[0], g_oai->class_time_ms[1],
		g_oai->class_time_ms[2], g_oai->class_time_ms[3],
		g_oai->class_time_ms[4], g_oai->class_time_ms[5]);
	mutex_unlock(&g_oai->lock);
	return len;
}

static struct kobj_attribute oai_attr_enabled = __ATTR_RW(enabled);
static struct kobj_attribute oai_attr_mode = __ATTR_RW(mode);
static struct kobj_attribute oai_attr_interval = __ATTR_RW(sample_interval_ms);
static struct kobj_attribute oai_attr_hyst = __ATTR_RW(hysteresis_ms);
static struct kobj_attribute oai_attr_override = __ATTR_RW(override_class);
static struct kobj_attribute oai_attr_weights = __ATTR_RW(weights);
static struct kobj_attribute oai_attr_features = __ATTR_RO(features);
static struct kobj_attribute oai_attr_state = __ATTR_RO(state);
static struct kobj_attribute oai_attr_stats = __ATTR_RO(stats);

static struct attribute *oai_attrs[] = {
	&oai_attr_enabled.attr,
	&oai_attr_mode.attr,
	&oai_attr_interval.attr,
	&oai_attr_hyst.attr,
	&oai_attr_override.attr,
	&oai_attr_weights.attr,
	&oai_attr_features.attr,
	&oai_attr_state.attr,
	&oai_attr_stats.attr,
	NULL,
};

static const struct attribute_group oai_attr_group = {
	.attrs = oai_attrs,
};

static int __init obsidian_ai_init(void)
{
	struct oai_state *ai;
	int ret;

	ai = kzalloc(sizeof(*ai), GFP_KERNEL);
	if (!ai)
		return -ENOMEM;

	mutex_init(&ai->lock);
	INIT_DELAYED_WORK(&ai->work, oai_work_fn);

	ai->enabled = true;
	ai->mode = 3; /* Smart Hybrid default */
	ai->sample_interval_ms = 1000;
	ai->hysteresis_ms = 2500;
	ai->override_class = -1;
	ai->active_class = OAI_DAILY_SMOOTH;
	ai->candidate_class = OAI_DAILY_SMOOTH;
	ai->confidence = 75;
	atomic_set(&ai->screen_on, 1);

	ai->kobj = kobject_create_and_add("obsidian_ai", kernel_kobj);
	if (!ai->kobj) {
		kfree(ai);
		return -ENOMEM;
	}

	ret = sysfs_create_group(ai->kobj, &oai_attr_group);
	if (ret) {
		kobject_put(ai->kobj);
		kfree(ai);
		return ret;
	}

	ai->drm_nb.notifier_call = oai_drm_notifier_cb;
	msm_drm_register_client(&ai->drm_nb);

	ai->input_handler.event = oai_input_event;
	ai->input_handler.connect = oai_input_connect;
	ai->input_handler.disconnect = oai_input_disconnect;
	ai->input_handler.name = "obsidian_ai_input";
	ai->input_handler.id_table = oai_input_ids;
	if (input_register_handler(&ai->input_handler) == 0)
		ai->input_registered = true;

	WRITE_ONCE(g_oai, ai);
	ai->last_sample_ns = ktime_get_ns();
	queue_delayed_work(system_power_efficient_wq, &ai->work,
			   msecs_to_jiffies(2000));

	pr_info("Obsidian AI Engine initialized (/sys/kernel/obsidian_ai/)\n");
	return 0;
}
late_initcall(obsidian_ai_init);
