/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Obsidian AI Engine — Real-time In-Kernel Telemetry & Fixed-Point Classifier
 * Copyright (C) 2026 AbdoElbanaa (Obsidian Kernel for miatoll / SM6250)
 */
#ifndef _LINUX_OBSIDIAN_AI_H
#define _LINUX_OBSIDIAN_AI_H

#ifdef CONFIG_OBSIDIAN_AI_ENGINE
void obsidian_ai_report_gpu(unsigned int busy_pct, unsigned int freq_mhz);
#else
static inline void obsidian_ai_report_gpu(unsigned int busy_pct,
					  unsigned int freq_mhz)
{
}
#endif

#endif /* _LINUX_OBSIDIAN_AI_H */
