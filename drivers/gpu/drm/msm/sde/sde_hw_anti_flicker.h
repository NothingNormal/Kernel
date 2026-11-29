/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _SDE_HW_ANTI_FLICKER_H_
#define _SDE_HW_ANTI_FLICKER_H_

#include <linux/types.h>
#include <uapi/drm/msm_drm_pp.h>

struct sde_connector;

#define SDE_AF_MODE_REGULAR		0U
#define SDE_AF_MODE_LOW_LIGHT		1U

#define SDE_AF_THRESHOLD_MIN		256U
#define SDE_AF_THRESHOLD_DEFAULT	1024U
#define SDE_AF_THRESHOLD_MAX		2048U

#define SDE_AF_SCALE_UNIT		1024U
#define SDE_AF_SCALE_MIN		180U
#define SDE_AF_PCC_UNITY		0x8000U

void sde_anti_flicker_register_connector(struct sde_connector *c_conn);
void sde_anti_flicker_unregister_connector(struct sde_connector *c_conn);

u32 sde_anti_flicker_adjust_bl(u32 requested_bl, u32 max_bl);
void sde_anti_flicker_sync_pcc(void);

bool sde_anti_flicker_pcc_active(void);
u32 sde_anti_flicker_get_pcc_scale_q10(void);
void sde_anti_flicker_pcc_adjust(u32 *data, int plane);
void sde_anti_flicker_pcc_adjust_v4_struct(struct drm_msm_pcc *pcc);

#endif /* _SDE_HW_ANTI_FLICKER_H_ */
