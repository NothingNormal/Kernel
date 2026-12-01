/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _LINUX_KSU_HIDEAPPS_H
#define _LINUX_KSU_HIDEAPPS_H

#include <linux/types.h>
#include <linux/uidgid.h>

struct dentry;
struct inode;
struct page;
struct qstr;
struct selinux_state;
struct task_struct;

/* Must stay in sync with KernelSU/uapi/extension.h */
#define KSU_HIDEAPP_FLAG_SUPERCALL_BLACKOUT  (1u << 0)
#define KSU_HIDEAPP_FLAG_VFS_AUTO_HIDE       (1u << 1)
#define KSU_HIDEAPP_FLAG_MOUNT_FORCE_HIDE    (1u << 2)
#define KSU_HIDEAPP_FLAG_SELINUX_MASK        (1u << 3)
#define KSU_HIDEAPP_FLAG_PROC_UID_HIDE       (1u << 4)
#define KSU_HIDEAPP_FLAG_CMDLINE_SANITIZE    (1u << 5)
#define KSU_HIDEAPP_FLAG_COVER_ISOLATED      (1u << 6)
#define KSU_HIDEAPP_FLAG_MAPS_SANITIZE       (1u << 7)
#define KSU_HIDEAPP_FLAG_KALLSYMS_UNAME_HIDE (1u << 8)
#define KSU_HIDEAPP_FLAG_CUSTOM_VFS_PATHS    (1u << 9)
#define KSU_HIDEAPP_FLAG_COMPANION_CLOAK     (1u << 10)
#define KSU_HIDEAPP_FLAG_NOMOUNT_BYPASS      (1u << 11)

#ifdef CONFIG_KSU
bool ksu_hideapps_is_current_hidden(u32 flag);
bool ksu_hideapps_is_uid_hidden(uid_t uid);
bool ksu_hideapps_is_uid_hidden_with_flag(uid_t uid, u32 flag);
bool ksu_hideapps_is_manager_uid(uid_t uid);
bool ksu_hideapps_is_manager_or_ksu_task(struct task_struct *task);
bool ksu_hideapps_is_target_uid_hidden_for_current(uid_t uid);
bool ksu_hideapps_is_target_task_hidden_for_current(struct task_struct *task);
void ksu_hideapps_sanitize_uts(char *release, size_t rlen, char *version, size_t vlen);
void ksu_hideapps_refresh_vfs_marks(void);
bool ksu_hideapps_should_hide_fuse_name(struct dentry *parent, const struct qstr *name);

bool ksu_selinux_hide_is_enabled(void);
bool ksu_selinux_hide_should_mask_current(void);
bool ksu_selinux_hide_is_ctx_hidden(const char *ctx, size_t len);
struct page *ksu_selinux_hide_get_fake_status_page(void);
struct selinux_state *ksu_selinux_hide_get_effective_state(struct selinux_state *real_state);
bool ksu_selinux_hide_is_sid_nonstock(struct selinux_state *real_state, u32 sid);
#else
static inline bool ksu_hideapps_is_current_hidden(u32 flag)
{
	return false;
}

static inline bool ksu_hideapps_is_uid_hidden(uid_t uid)
{
	return false;
}

static inline bool ksu_hideapps_is_uid_hidden_with_flag(uid_t uid, u32 flag)
{
	return false;
}

static inline bool ksu_hideapps_is_manager_uid(uid_t uid)
{
	return false;
}

static inline bool ksu_hideapps_is_manager_or_ksu_task(struct task_struct *task)
{
	return false;
}

static inline bool ksu_hideapps_is_target_uid_hidden_for_current(uid_t uid)
{
	return false;
}

static inline bool ksu_hideapps_is_target_task_hidden_for_current(struct task_struct *task)
{
	return false;
}

static inline void ksu_hideapps_sanitize_uts(char *release, size_t rlen, char *version, size_t vlen)
{
}

static inline void ksu_hideapps_refresh_vfs_marks(void)
{
}

static inline bool ksu_hideapps_should_hide_fuse_name(struct dentry *parent, const struct qstr *name)
{
	return false;
}

static inline bool ksu_selinux_hide_is_enabled(void)
{
	return false;
}

static inline bool ksu_selinux_hide_should_mask_current(void)
{
	return false;
}

static inline bool ksu_selinux_hide_is_ctx_hidden(const char *ctx, size_t len)
{
	return false;
}

static inline struct page *ksu_selinux_hide_get_fake_status_page(void)
{
	return NULL;
}

static inline struct selinux_state *ksu_selinux_hide_get_effective_state(struct selinux_state *real_state)
{
	return real_state;
}

static inline bool ksu_selinux_hide_is_sid_nonstock(struct selinux_state *real_state, u32 sid)
{
	return false;
}
#endif

#endif /* _LINUX_KSU_HIDEAPPS_H */
