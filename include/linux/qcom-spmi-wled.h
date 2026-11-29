/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _QCOM_SPMI_WLED_H
#define _QCOM_SPMI_WLED_H

#include <linux/types.h>

#if IS_ENABLED(CONFIG_BACKLIGHT_QCOM_SPMI_WLED)
void qcom_wled_set_cabc_force_off(bool force_off);
bool qcom_wled_is_cabc_forced_off(void);
#else
static inline void qcom_wled_set_cabc_force_off(bool force_off)
{
}

static inline bool qcom_wled_is_cabc_forced_off(void)
{
	return false;
}
#endif

#endif /* _QCOM_SPMI_WLED_H */
