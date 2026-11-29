/*
 * Copyright (C) 2026 The LineageOS Project
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License version 2 and
 * only version 2 as published by the Free Software Foundation.
 *
 * Hardware-calibrated DC dimming + CABC lock controller for SM6250 LCD panels
 * with PM6150L WLED5 backlight and SDE DSPP PCC attenuation.
 */

#define pr_fmt(fmt) "sde_anti_flicker: " fmt

#include <linux/atomic.h>
#include <linux/backlight.h>
#include <linux/bitops.h>
#include <linux/kernel.h>
#include <linux/math64.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/platform_device.h>
#include <linux/qcom-spmi-wled.h>

#include "sde_connector.h"
#include "sde_hw_anti_flicker.h"

#define AF_PLATFORM_DEV		"anti_flicker"
#define AF_PCC_CONST_MASK	0xFFFFU
#define AF_PCC_COEFF_MASK	0x3FFFFU
#define AF_MAX_BL_DEFAULT	4095U

extern void sde_cp_force_pcc_update(void);

struct sde_anti_flicker_state {
	struct mutex lock;
	struct sde_connector *primary_conn;
	u32 mode;
	u32 threshold;
	u32 requested_bl;
	u32 hw_bl;
	u32 max_bl;
	atomic_t pcc_scale_q10;
	atomic_t pcc_dirty;
};

static struct sde_anti_flicker_state af_state = {
	.lock = __MUTEX_INITIALIZER(af_state.lock),
	.mode = SDE_AF_MODE_REGULAR,
	.threshold = SDE_AF_THRESHOLD_DEFAULT,
	.max_bl = AF_MAX_BL_DEFAULT,
	.pcc_scale_q10 = ATOMIC_INIT(SDE_AF_SCALE_UNIT),
	.pcc_dirty = ATOMIC_INIT(0),
};

/*
 * Computes Q10 perceptual pixel transmittance scale ~= (req_bl / floor_bl)^(5/8)
 * using integer square roots. Ensures smooth luminance continuity right at the
 * hardware WLED floor crossover without low-level shadow crush.
 */
static u32 af_compute_scale_q10(u32 req_bl, u32 floor_bl)
{
	u32 ratio_q20;
	u32 s_half;
	u32 s_quarter;
	u32 s_eighth;
	u32 scale_q10;

	if (!req_bl || !floor_bl || req_bl >= floor_bl)
		return SDE_AF_SCALE_UNIT;

	ratio_q20 = (u32)div_u64(((u64)req_bl) << 20, floor_bl);
	s_half = int_sqrt(ratio_q20);
	s_quarter = int_sqrt((u64)s_half << 10);
	s_eighth = int_sqrt((u64)s_quarter << 10);
	scale_q10 = (s_half * s_eighth) >> 10;

	return clamp_t(u32, scale_q10, SDE_AF_SCALE_MIN, SDE_AF_SCALE_UNIT);
}

static inline u32 af_scale_pcc_coeff(u32 raw, u32 mask, int sign_bit,
				     u32 scale_q10)
{
	s32 sval;
	s64 scaled;

	if (!raw)
		return 0;

	sval = sign_extend32(raw & mask, sign_bit);
	scaled = div_s64((s64)sval * (s64)scale_q10 +
			 (sval >= 0 ? (SDE_AF_SCALE_UNIT / 2) :
				      -(SDE_AF_SCALE_UNIT / 2)),
			 SDE_AF_SCALE_UNIT);
	return (u32)scaled & mask;
}

void sde_anti_flicker_register_connector(struct sde_connector *c_conn)
{
	if (!c_conn || c_conn->base.connector_type != DRM_MODE_CONNECTOR_DSI)
		return;

	mutex_lock(&af_state.lock);
	if (!af_state.primary_conn)
		af_state.primary_conn = c_conn;
	mutex_unlock(&af_state.lock);
}

void sde_anti_flicker_unregister_connector(struct sde_connector *c_conn)
{
	if (!c_conn)
		return;

	mutex_lock(&af_state.lock);
	if (af_state.primary_conn == c_conn)
		af_state.primary_conn = NULL;
	mutex_unlock(&af_state.lock);
}

u32 sde_anti_flicker_adjust_bl(u32 requested_bl, u32 max_bl)
{
	u32 hw_bl = requested_bl;
	u32 floor_bl;
	u32 new_scale = SDE_AF_SCALE_UNIT;
	u32 old_scale;

	mutex_lock(&af_state.lock);
	if (max_bl > 0)
		af_state.max_bl = max_bl;
	af_state.requested_bl = requested_bl;

	floor_bl = min_t(u32, af_state.threshold, af_state.max_bl);
	if (requested_bl > 0 && af_state.mode == SDE_AF_MODE_LOW_LIGHT &&
	    requested_bl < floor_bl) {
		hw_bl = floor_bl;
		new_scale = af_compute_scale_q10(requested_bl, floor_bl);
	}

	af_state.hw_bl = hw_bl;
	old_scale = (u32)atomic_xchg(&af_state.pcc_scale_q10, (int)new_scale);
	if (old_scale != new_scale)
		atomic_set(&af_state.pcc_dirty, 1);

	mutex_unlock(&af_state.lock);
	return hw_bl;
}

void sde_anti_flicker_sync_pcc(void)
{
	if (atomic_xchg(&af_state.pcc_dirty, 0))
		sde_cp_force_pcc_update();
}

bool sde_anti_flicker_pcc_active(void)
{
	return READ_ONCE(af_state.mode) == SDE_AF_MODE_LOW_LIGHT &&
	       atomic_read(&af_state.pcc_scale_q10) < SDE_AF_SCALE_UNIT;
}

u32 sde_anti_flicker_get_pcc_scale_q10(void)
{
	if (READ_ONCE(af_state.mode) != SDE_AF_MODE_LOW_LIGHT)
		return SDE_AF_SCALE_UNIT;
	return (u32)atomic_read(&af_state.pcc_scale_q10);
}

void sde_anti_flicker_pcc_adjust(u32 *data, int plane)
{
	u32 scale_q10;
	int offset;

	if (!data || plane < 0 || plane >= 3)
		return;

	scale_q10 = sde_anti_flicker_get_pcc_scale_q10();
	if (scale_q10 >= SDE_AF_SCALE_UNIT)
		return;

	data[plane] = af_scale_pcc_coeff(data[plane], AF_PCC_CONST_MASK, 15,
					  scale_q10);
	for (offset = 3; offset <= 30; offset += 3) {
		int idx = plane + offset;

		data[idx] = af_scale_pcc_coeff(data[idx], AF_PCC_COEFF_MASK, 17,
					       scale_q10);
	}
}

static void af_scale_coeff_struct(struct drm_msm_pcc_coeff *c, u32 scale_q10)
{
	c->c = af_scale_pcc_coeff(c->c, AF_PCC_CONST_MASK, 15, scale_q10);
	c->r = af_scale_pcc_coeff(c->r, AF_PCC_COEFF_MASK, 17, scale_q10);
	c->g = af_scale_pcc_coeff(c->g, AF_PCC_COEFF_MASK, 17, scale_q10);
	c->b = af_scale_pcc_coeff(c->b, AF_PCC_COEFF_MASK, 17, scale_q10);
	c->rg = af_scale_pcc_coeff(c->rg, AF_PCC_COEFF_MASK, 17, scale_q10);
	c->rb = af_scale_pcc_coeff(c->rb, AF_PCC_COEFF_MASK, 17, scale_q10);
	c->gb = af_scale_pcc_coeff(c->gb, AF_PCC_COEFF_MASK, 17, scale_q10);
	c->rgb = af_scale_pcc_coeff(c->rgb, AF_PCC_COEFF_MASK, 17, scale_q10);
}

void sde_anti_flicker_pcc_adjust_v4_struct(struct drm_msm_pcc *pcc)
{
	u32 scale_q10;

	if (!pcc)
		return;

	scale_q10 = sde_anti_flicker_get_pcc_scale_q10();
	if (scale_q10 >= SDE_AF_SCALE_UNIT)
		return;

	af_scale_coeff_struct(&pcc->r, scale_q10);
	af_scale_coeff_struct(&pcc->g, scale_q10);
	af_scale_coeff_struct(&pcc->b, scale_q10);
	pcc->r_rr = af_scale_pcc_coeff(pcc->r_rr, AF_PCC_COEFF_MASK, 17, scale_q10);
	pcc->r_gg = af_scale_pcc_coeff(pcc->r_gg, AF_PCC_COEFF_MASK, 17, scale_q10);
	pcc->r_bb = af_scale_pcc_coeff(pcc->r_bb, AF_PCC_COEFF_MASK, 17, scale_q10);
	pcc->g_rr = af_scale_pcc_coeff(pcc->g_rr, AF_PCC_COEFF_MASK, 17, scale_q10);
	pcc->g_gg = af_scale_pcc_coeff(pcc->g_gg, AF_PCC_COEFF_MASK, 17, scale_q10);
	pcc->g_bb = af_scale_pcc_coeff(pcc->g_bb, AF_PCC_COEFF_MASK, 17, scale_q10);
	pcc->b_rr = af_scale_pcc_coeff(pcc->b_rr, AF_PCC_COEFF_MASK, 17, scale_q10);
	pcc->b_gg = af_scale_pcc_coeff(pcc->b_gg, AF_PCC_COEFF_MASK, 17, scale_q10);
	pcc->b_bb = af_scale_pcc_coeff(pcc->b_bb, AF_PCC_COEFF_MASK, 17, scale_q10);
}

static void af_apply_live_update(void)
{
	struct sde_connector *conn;

	mutex_lock(&af_state.lock);
	conn = af_state.primary_conn;
	mutex_unlock(&af_state.lock);

	if (conn && conn->bl_device) {
		backlight_update_status(conn->bl_device);
		sde_anti_flicker_sync_pcc();
	} else {
		sde_cp_force_pcc_update();
	}
}

static ssize_t mode_show(struct device *dev, struct device_attribute *attr,
			 char *buf)
{
	return scnprintf(buf, 8, "%u\n", READ_ONCE(af_state.mode));
}

static ssize_t mode_store(struct device *dev, struct device_attribute *attr,
			  const char *buf, size_t count)
{
	u32 val;
	int ret;

	ret = kstrtouint(buf, 10, &val);
	if (ret || val > SDE_AF_MODE_LOW_LIGHT)
		return -EINVAL;

	mutex_lock(&af_state.lock);
	if (af_state.mode == val) {
		mutex_unlock(&af_state.lock);
		return count;
	}
	WRITE_ONCE(af_state.mode, val);
	if (val == SDE_AF_MODE_REGULAR) {
		atomic_set(&af_state.pcc_scale_q10, SDE_AF_SCALE_UNIT);
		atomic_set(&af_state.pcc_dirty, 1);
	}
	mutex_unlock(&af_state.lock);

	qcom_wled_set_cabc_force_off(val == SDE_AF_MODE_LOW_LIGHT);
	af_apply_live_update();

	return count;
}

static ssize_t dc_show(struct device *dev, struct device_attribute *attr,
		       char *buf)
{
	return mode_show(dev, attr, buf);
}

static ssize_t dc_store(struct device *dev, struct device_attribute *attr,
			const char *buf, size_t count)
{
	return mode_store(dev, attr, buf, count);
}

static ssize_t threshold_show(struct device *dev, struct device_attribute *attr,
			      char *buf)
{
	return scnprintf(buf, 12, "%u\n", READ_ONCE(af_state.threshold));
}

static ssize_t threshold_store(struct device *dev,
			       struct device_attribute *attr,
			       const char *buf, size_t count)
{
	u32 val;
	int ret;

	ret = kstrtouint(buf, 10, &val);
	if (ret || val < SDE_AF_THRESHOLD_MIN || val > SDE_AF_THRESHOLD_MAX)
		return -EINVAL;

	mutex_lock(&af_state.lock);
	af_state.threshold = val;
	mutex_unlock(&af_state.lock);

	if (READ_ONCE(af_state.mode) == SDE_AF_MODE_LOW_LIGHT)
		af_apply_live_update();

	return count;
}

static ssize_t status_show(struct device *dev, struct device_attribute *attr,
			   char *buf)
{
	u32 mode, threshold, req_bl, hw_bl, max_bl, pcc_q10;
	bool cabc_off;

	mutex_lock(&af_state.lock);
	mode = af_state.mode;
	threshold = af_state.threshold;
	req_bl = af_state.requested_bl;
	hw_bl = af_state.hw_bl;
	max_bl = af_state.max_bl;
	pcc_q10 = (u32)atomic_read(&af_state.pcc_scale_q10);
	mutex_unlock(&af_state.lock);

	cabc_off = qcom_wled_is_cabc_forced_off();

	return scnprintf(buf, 128,
			 "mode=%u threshold=%u req_bl=%u hw_bl=%u max_bl=%u pcc_q10=%u cabc_off=%u\n",
			 mode, threshold, req_bl, hw_bl, max_bl, pcc_q10,
			 cabc_off ? 1U : 0U);
}

static DEVICE_ATTR_RW(mode);
static DEVICE_ATTR_RW(dc);
static DEVICE_ATTR_RW(threshold);
static DEVICE_ATTR_RO(status);

static struct attribute *af_attrs[] = {
	&dev_attr_mode.attr,
	&dev_attr_dc.attr,
	&dev_attr_threshold.attr,
	&dev_attr_status.attr,
	NULL,
};

static const struct attribute_group af_attr_group = {
	.attrs = af_attrs,
};

static int sde_hw_anti_flicker_probe(struct platform_device *pdev)
{
	int ret = sysfs_create_group(&pdev->dev.kobj, &af_attr_group);

	if (ret)
		pr_err("unable to create anti_flicker sysfs group: %d\n", ret);
	return ret;
}

static int sde_hw_anti_flicker_remove(struct platform_device *pdev)
{
	sysfs_remove_group(&pdev->dev.kobj, &af_attr_group);
	return 0;
}

static struct platform_driver sde_hw_anti_flicker_driver = {
	.probe = sde_hw_anti_flicker_probe,
	.remove = sde_hw_anti_flicker_remove,
	.driver = {
		.name = AF_PLATFORM_DEV,
		.owner = THIS_MODULE,
	},
};

static struct platform_device sde_hw_anti_flicker_device = {
	.name = AF_PLATFORM_DEV,
};

static int __init sde_hw_anti_flicker_init(void)
{
	int ret;

	ret = platform_driver_register(&sde_hw_anti_flicker_driver);
	if (ret) {
		pr_err("unable to register driver: %d\n", ret);
		return ret;
	}

	ret = platform_device_register(&sde_hw_anti_flicker_device);
	if (ret) {
		pr_err("unable to register device: %d\n", ret);
		platform_driver_unregister(&sde_hw_anti_flicker_driver);
		return ret;
	}

	return 0;
}
late_initcall(sde_hw_anti_flicker_init);
