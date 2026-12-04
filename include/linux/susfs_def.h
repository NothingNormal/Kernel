#ifndef KSU_SUSFS_DEF_H
#define KSU_SUSFS_DEF_H

#include <linux/bits.h>
#include <linux/bitmap.h>
#include <linux/string.h>
/* 4.14: current_uid() / test_thread_flag() used below are not pulled in by every includer */
#include <linux/cred.h>

/********/
/* ENUM */
/********/
/* shared with userspace ksu_susfs tool */
#define SUSFS_MAGIC 0xFAFAFAFA
#define CMD_SUSFS_ADD_SUS_PATH 0x55550
#define CMD_SUSFS_SET_ANDROID_DATA_ROOT_PATH 0x55551 /* deprecated */
#define CMD_SUSFS_SET_SDCARD_ROOT_PATH 0x55552 /* deprecated */
#define CMD_SUSFS_ADD_SUS_PATH_LOOP 0x55553
#define CMD_SUSFS_SET_SUS_PATH_UID_FILTER 0x55554
#define CMD_SUSFS_ADD_SUS_MOUNT 0x55560 /* deprecated */
#define CMD_SUSFS_HIDE_SUS_MNTS_FOR_NON_SU_PROCS 0x55561
#define CMD_SUSFS_UMOUNT_FOR_ZYGOTE_ISO_SERVICE 0x55562 /* deprecated */
#define CMD_SUSFS_ADD_SUS_KSTAT 0x55570
#define CMD_SUSFS_UPDATE_SUS_KSTAT 0x55571
#define CMD_SUSFS_ADD_SUS_KSTAT_STATICALLY 0x55572
#define CMD_SUSFS_ADD_TRY_UMOUNT 0x55580 /* deprecated */
#define CMD_SUSFS_SET_UNAME 0x55590
#define CMD_SUSFS_ENABLE_LOG 0x555a0
#define CMD_SUSFS_SET_CMDLINE_OR_BOOTCONFIG 0x555b0
#define CMD_SUSFS_ADD_OPEN_REDIRECT 0x555c0
#define CMD_SUSFS_SHOW_VERSION 0x555e1
#define CMD_SUSFS_SHOW_ENABLED_FEATURES 0x555e2
#define CMD_SUSFS_SHOW_VARIANT 0x555e3
#define CMD_SUSFS_SHOW_SUS_SU_WORKING_MODE 0x555e4 /* deprecated */
#define CMD_SUSFS_IS_SUS_SU_READY 0x555f0 /* deprecated */
#define CMD_SUSFS_SUS_SU 0x60000 /* deprecated */
#define CMD_SUSFS_ENABLE_AVC_LOG_SPOOFING 0x60010
#define CMD_SUSFS_ADD_SUS_MAP 0x60020
#define CMD_SUSFS_SET_PRIORITY_UID_FILTER 0x60030
#define CMD_SUSFS_GET_RUNTIME_STATE 0x60040
#define CMD_SUSFS_CHECK_PATH_STATE 0x60041

#define SUSFS_RUNTIME_STATE_ABI_VERSION 1
#define SUSFS_RUNTIME_FILTER_PREVIEW_SIZE 4096

/* Runtime-state capability bits */
#define SUSFS_RT_CAP_ENABLE_LOG            (1U << 0)
#define SUSFS_RT_CAP_AVC_LOG_SPOOFING      (1U << 1)
#define SUSFS_RT_CAP_HIDE_SUS_MNTS         (1U << 2)
#define SUSFS_RT_CAP_SPOOF_UNAME           (1U << 3)
#define SUSFS_RT_CAP_SPOOF_CMDLINE         (1U << 4)
#define SUSFS_RT_CAP_SUS_PATH              (1U << 5)
#define SUSFS_RT_CAP_SUS_PATH_UID_FILTER   (1U << 6)
#define SUSFS_RT_CAP_PRIORITY_UID_FILTER   (1U << 7)
#define SUSFS_RT_CAP_SUS_KSTAT             (1U << 8)
#define SUSFS_RT_CAP_SUS_MAP               (1U << 9)
#define SUSFS_RT_CAP_OPEN_REDIRECT         (1U << 10)

/* Runtime-state live boolean flags */
#define SUSFS_RT_FLAG_ENABLE_LOG           (1U << 0)
#define SUSFS_RT_FLAG_AVC_LOG_SPOOFING     (1U << 1)
#define SUSFS_RT_FLAG_HIDE_SUS_MNTS        (1U << 2)
#define SUSFS_RT_FLAG_UNAME_ACTIVE         (1U << 3)
#define SUSFS_RT_FLAG_CMDLINE_ACTIVE       (1U << 4)
#define SUSFS_RT_FLAG_PRIORITY_FILTER_SET  (1U << 5)
#define SUSFS_RT_FLAG_SUS_PATH_FILTER_SET  (1U << 6)

/* Path-state verification kinds */
#define SUSFS_PATH_CHECK_SUS_PATH          1U
#define SUSFS_PATH_CHECK_SUS_PATH_LOOP     2U
#define SUSFS_PATH_CHECK_SUS_MAP           3U
#define SUSFS_PATH_CHECK_SUS_KSTAT         4U
#define SUSFS_PATH_CHECK_OPEN_REDIRECT     5U

#define SUSFS_MAX_LEN_PATHNAME 256 // 256 should address many paths already unless you are doing some strange experimental stuff, then set your own desired length
#define SUSFS_FAKE_CMDLINE_OR_BOOTCONFIG_SIZE 8192 // 8192 is enough I guess
#define SUSFS_ENABLED_FEATURES_SIZE 8192 // 8192 is enough I guess
#define SUSFS_MAX_VERSION_BUFSIZE 16
#define SUSFS_MAX_VARIANT_BUFSIZE 16

#define TRY_UMOUNT_DEFAULT 0 /* used by susfs_try_umount() */
#define TRY_UMOUNT_DETACH 1 /* used by susfs_try_umount() */

#define DEFAULT_KSU_MNT_ID 2000000000 /* used for mounts created or single cloned by ksu process */
#define DEFAULT_KSU_MNT_GROUP_ID 200000 /* used by mount->mnt_group_id */
#define DEFAULT_KSU_MNT_MINOR_DEV (1 << 12) /* should be way enough, here minor(dev) begins with 4097 */

#ifndef FUSE_SUPER_MAGIC
#define FUSE_SUPER_MAGIC 0x65735546
#endif

/*
 * mnt->mnt.mnt_flags => An 'int' primitive storing flag 'VFSMOUNT_MNT_FLAGS_'
 * task_struct->thread_info.flags => storing flag 'TIF_' which is an unsigned long primitive :D
 * inode->i_mapping->flags => An 'unsigned long' primitive storing flag 'AS_FLAGS_', bit 1 to 31 is not usable since 6.12
 * nd->state => storing flag 'ND_STATE_'
 * nd->flags => storing flag 'ND_FLAGS_'
 * statx request_mark => storing flag 'STATX_'
 */

#define VFSMOUNT_MNT_FLAGS_KSU_UNSHARED_MNT 0x80000000 /* used for mounts that are unshared by ksu process */

#define TIF_PROC_UMOUNTED 33
#define TIF_PROC_NO_SU 34
#define TIF_PROC_UMOUNTED_FOR_ZYGOTE_NEXT 35
#define TIF_KSU_HIDEAPP 36

#define AS_FLAGS_SUS_PATH 33
#define AS_FLAGS_SUS_MOUNT 34
#define AS_FLAGS_SUS_KSTAT 35
#define AS_FLAGS_OPEN_REDIRECT 36
#define AS_FLAGS_SUS_MAP 39
#define AS_FLAGS_KSU_HIDEAPP_PATH 40
#define AS_FLAGS_KSU_HIDEAPP_CUSTOM_PATH 41
#define AS_FLAGS_KSU_HIDEAPP_CLOAK_PATH 42

#define ND_STATE_LOOKUP_LAST 32
#define ND_STATE_OPEN_LAST 64
#define ND_FLAGS_LOOKUP_LAST 0x2000000

#define STATX_SUS_KSTAT 0x10000000U
#define STATX_SUS_KSTAT_FUSE 0x20000000U

static inline bool susfs_starts_with(const char *str, const char *prefix) {
    while (*prefix) {
        if (*str++ != *prefix++)
            return false;
    }
    return true;
}

static inline bool susfs_ends_with(const char *str, const char *suffix) {
	size_t str_len, suffix_len;

	if (!str || !suffix)
		return false;

	str_len = strlen(str);
	suffix_len = strlen(suffix);

	if (suffix_len > str_len)
		return false;

	return !strcmp(str + str_len - suffix_len, suffix);
}

static inline bool susfs_is_current_app_uid(void) {
	return ((current_uid().val % 100000) >= 10000);
}

static inline bool susfs_is_current_proc_umounted(void) {
	return (likely(test_thread_flag(TIF_PROC_UMOUNTED)));
}

static inline void susfs_set_current_proc_umounted(void) {
	set_thread_flag(TIF_PROC_UMOUNTED);
}

static inline void susfs_clear_current_proc_umounted(void) {
	clear_thread_flag(TIF_PROC_UMOUNTED);
}

static inline bool susfs_is_current_proc_umounted_for_zygote_next(void) {
	return (likely(test_thread_flag(TIF_PROC_UMOUNTED_FOR_ZYGOTE_NEXT)));
}

static inline void susfs_set_current_proc_umounted_for_zygote_next(void) {
	set_thread_flag(TIF_PROC_UMOUNTED_FOR_ZYGOTE_NEXT);
}

static inline void susfs_clear_current_proc_umounted_for_zygote_next(void) {
	clear_thread_flag(TIF_PROC_UMOUNTED_FOR_ZYGOTE_NEXT);
}

static inline bool susfs_is_current_proc_umounted_app(void) {
	return (likely(test_thread_flag(TIF_PROC_UMOUNTED)) &&
			current_uid().val >= 10000);
}

static inline bool susfs_is_current_proc_no_su(void) {
	return (likely(test_thread_flag(TIF_PROC_NO_SU)));
}

static inline void susfs_set_current_proc_no_su(void) {
	set_thread_flag(TIF_PROC_NO_SU);
}

static inline void susfs_clear_current_proc_no_su(void) {
	clear_thread_flag(TIF_PROC_NO_SU);
}

static inline bool ksu_test_current_hideapp_flag(void) {
	return unlikely(test_thread_flag(TIF_KSU_HIDEAPP));
}

static inline void ksu_set_current_hideapp(void) {
	set_thread_flag(TIF_KSU_HIDEAPP);
}

static inline void ksu_clear_current_hideapp(void) {
	clear_thread_flag(TIF_KSU_HIDEAPP);
}

#define SUSFS_IS_INODE_SUS_MAP(inode) \
		inode && inode->i_mapping && \
		unlikely(test_bit(AS_FLAGS_SUS_MAP, &inode->i_mapping->flags)) && \
		susfs_is_current_proc_umounted_app()

#define SUSFS_IS_INODE_OPEN_REDIRECT_WITHOUT_UID_CHECK(inode) \
		inode && inode->i_mapping && \
		unlikely(test_bit(AS_FLAGS_OPEN_REDIRECT, &inode->i_mapping->flags))

#define SUSFS_IS_INODE_OPEN_REDIRECT(inode) \
		inode && inode->i_mapping && \
		unlikely(test_bit(AS_FLAGS_OPEN_REDIRECT, &inode->i_mapping->flags)) && \
		susfs_is_current_proc_umounted_app()
#endif // #ifndef KSU_SUSFS_DEF_H
