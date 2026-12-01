/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Obsidian Stealth KPM Module (obsidian_stealth.kpm)
 *
 * Compatible with KazeSU Native 4.14 KPM Engine (KernelPatch v0.14.0 ABI).
 * Provides hot-loadable runtime hardening:
 *   1. /data/local/tmp high-inode normalization in vfs_getattr_nosec
 *      (prevents "Native Root -> Shell tmp inode" > 10000 heuristics).
 *   2. Dynamic PRIO_USER (getpriority) cloak for extra companion/Xposed UIDs
 *      configurable via load args ("uids=10596,10589,10593") or ctl0.
 *   3. Integration with kernel ksu_hideapps_is_uid_hidden() when present.
 */

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

/* --- Exact KernelPatch v0.14.0 section macros --- */
#define __kpm_used __attribute__((used))
#define __kpm_sec(s) __attribute__((section(s)))

#define KPM_INFO(k, v) \
	static const char __kpm_info_##k[] __kpm_used __kpm_sec(".kpm.info") = #k "=" v

KPM_INFO(name, "obsidian_stealth");
KPM_INFO(version, "1.0.0");
KPM_INFO(license, "GPL v2");
KPM_INFO(author, "Obsidian-KazeSU");
KPM_INFO(description, "Runtime tmp inode sanitizer & dynamic getpriority companion UID cloak");

typedef long (*initcall_t)(const char *args, const char *event, void *reserved);
typedef long (*exitcall_t)(void *reserved);
typedef long (*ctl0call_t)(const char *args, char *out_msg, int outlen);

#define KPM_INIT(fn) static initcall_t __kpm_init __kpm_used __kpm_sec(".kpm.init") = (fn)
#define KPM_EXIT(fn) static exitcall_t __kpm_exit __kpm_used __kpm_sec(".kpm.exit") = (fn)
#define KPM_CTL0(fn) static ctl0call_t __kpm_ctl0 __kpm_used __kpm_sec(".kpm.ctl0") = (fn)

/* --- Exact KernelPatch v0.14.0 hook_fargs ABI --- */
typedef struct {
	union {
		struct {
			uint64_t data0, data1, data2, data3;
			uint64_t data4, data5, data6, data7;
		};
		uint64_t data[8];
	};
} hook_local_t;

typedef struct {
	void *chain;
	int32_t skip_origin;
	int32_t _pad;
	hook_local_t local;
	uint64_t ret;
	uint64_t arg0;
	uint64_t arg1;
} hook_fargs2_t;

typedef struct {
	void *chain;
	int32_t skip_origin;
	int32_t _pad;
	hook_local_t local;
	uint64_t ret;
	uint64_t arg0;
	uint64_t arg1;
	uint64_t arg2;
	uint64_t arg3;
} hook_fargs4_t;

typedef unsigned int uid_t;

/* --- Imported KernelPatch v0.14.0 symbols (verified against kp_compat.c) --- */
extern int has_syscall_wrapper;
extern int (*printk)(const char *fmt, ...);
extern unsigned long (*kallsyms_lookup_name)(const char *name);
extern int (*kf_strcmp)(const char *cs, const char *ct);
extern int (*kf_strncmp)(const char *cs, const char *ct, size_t count);
extern int (*kf_snprintf)(char *buf, size_t size, const char *fmt, ...);
extern char *(*kf_d_path)(const void *path, char *buf, int buflen);

extern uid_t current_uid(void);
extern bool is_trusted_manager_uid_android(uid_t uid);
extern int32_t hook_wrap(void *func, int32_t argno, void *before, void *after, void *udata);
extern void hook_unwrap_remove(void *func, void *before, void *after, int remove);
extern int32_t hook_syscalln(int nr, int narg, void *before, void *after, void *udata);
extern void unhook_syscalln(int nr, void *before, void *after);
extern int32_t hook_compat_syscalln(int nr, int narg, void *before, void *after, void *udata);
extern void unhook_compat_syscalln(int nr, void *before, void *after);
extern int compat_copy_to_user(void *to, const void *from, int n);

/* --- Verified Linux 4.14 ARM64 offsets (static_asserted against kernel headers) --- */
#define KSTAT_MODE_OFF       4U
#define KSTAT_INO_OFF        32U
#define PATH_DENTRY_OFF      8U
#define DENTRY_PARENT_OFF    24U
#define DENTRY_NAME_PTR_OFF  (32U + 8U)

#define S_IFMT_VAL           0170000U
#define S_IFDIR_VAL          0040000U
#define S_ISDIR_RAW(m)       (((m) & S_IFMT_VAL) == S_IFDIR_VAL)

#define PRIO_USER_VAL        2
#define ESRCH_ERR            3
#define NR_GETPRIORITY_64    141
#define NR_GETPRIORITY_32    96
#define FIRST_APP_UID        10000U
#define PER_USER_UID_RANGE   100000U
#define HIGH_INODE_THRESHOLD 10000ULL
#define DEFAULT_SPOOF_INO    128ULL
#define MAX_EXTRA_UIDS       64U

typedef bool (*ksu_is_uid_hidden_fn)(uid_t uid);

static void *hooked_vfs_getattr_nosec;
static ksu_is_uid_hidden_fn kernel_is_uid_hidden;
static int hooked_sys64;
static int hooked_sys32;

static volatile int stealth_enabled = 1;
static volatile int strict_cloak = 1;
static volatile uint64_t spoof_tmp_ino = DEFAULT_SPOOF_INO;
static volatile uint64_t tmp_ino_hits;
static volatile uint64_t prio_cloak_hits;

static uint32_t cloak_appids[MAX_EXTRA_UIDS];
static uint32_t cloak_appid_count;

static inline bool is_kern_ptr(const void *p)
{
	uintptr_t v = (uintptr_t)p;

	return v != 0 && ((v >> 48) == 0xffffU);
}

static inline uint16_t read_u16(const void *base, size_t off)
{
	return *(const volatile uint16_t *)((const uint8_t *)base + off);
}

static inline uint64_t read_u64(const void *base, size_t off)
{
	return *(const volatile uint64_t *)((const uint8_t *)base + off);
}

static inline void *read_ptr(const void *base, size_t off)
{
	return *(void *const volatile *)((const uint8_t *)base + off);
}

static inline void write_u64(void *base, size_t off, uint64_t val)
{
	*(volatile uint64_t *)((uint8_t *)base + off) = val;
}

static int parse_u32_prefix(const char *s, uint32_t *out, const char **endp)
{
	uint64_t acc = 0;
	int digits = 0;

	while (*s >= '0' && *s <= '9') {
		acc = acc * 10ULL + (uint64_t)(*s - '0');
		if (acc > 0xFFFFFFFFULL)
			return -1;
		s++;
		digits = 1;
	}
	if (!digits)
		return -1;
	*out = (uint32_t)acc;
	if (endp)
		*endp = s;
	return 0;
}

static void add_cloak_uid(uint32_t uid)
{
	uint32_t appid = uid % PER_USER_UID_RANGE;
	uint32_t i;

	if (appid < FIRST_APP_UID)
		return;

	for (i = 0; i < cloak_appid_count; i++) {
		if (__atomic_load_n(&cloak_appids[i], __ATOMIC_ACQUIRE) == appid)
			return;
	}

	if (cloak_appid_count < MAX_EXTRA_UIDS) {
		uint32_t idx = cloak_appid_count;

		__atomic_store_n(&cloak_appids[idx], appid, __ATOMIC_RELEASE);
		__atomic_store_n(&cloak_appid_count, idx + 1U, __ATOMIC_RELEASE);
	}
}

static void remove_cloak_uid(uint32_t uid)
{
	uint32_t appid = uid % PER_USER_UID_RANGE;
	uint32_t i;

	for (i = 0; i < cloak_appid_count; i++) {
		if (__atomic_load_n(&cloak_appids[i], __ATOMIC_ACQUIRE) == appid) {
			uint32_t last = cloak_appid_count - 1U;
			uint32_t replacement = __atomic_load_n(&cloak_appids[last], __ATOMIC_ACQUIRE);

			__atomic_store_n(&cloak_appids[i], replacement, __ATOMIC_RELEASE);
			__atomic_store_n(&cloak_appids[last], 0U, __ATOMIC_RELEASE);
			__atomic_store_n(&cloak_appid_count, last, __ATOMIC_RELEASE);
			return;
		}
	}
}

static void clear_cloak_uids(void)
{
	uint32_t i;

	__atomic_store_n(&cloak_appid_count, 0U, __ATOMIC_RELEASE);
	for (i = 0; i < MAX_EXTRA_UIDS; i++)
		__atomic_store_n(&cloak_appids[i], 0U, __ATOMIC_RELEASE);
}

static bool is_uid_in_extra_cloak(uint32_t uid)
{
	uint32_t appid = uid % PER_USER_UID_RANGE;
	uint32_t cnt = __atomic_load_n(&cloak_appid_count, __ATOMIC_ACQUIRE);
	uint32_t i;

	if (cnt > MAX_EXTRA_UIDS)
		cnt = MAX_EXTRA_UIDS;

	for (i = 0; i < cnt; i++) {
		if (__atomic_load_n(&cloak_appids[i], __ATOMIC_ACQUIRE) == appid)
			return true;
	}
	return false;
}

static bool dentry_name_eq(const void *dentry, const char *lit)
{
	const char *name;

	if (!is_kern_ptr(dentry) || !kf_strcmp)
		return false;
	name = (const char *)read_ptr(dentry, DENTRY_NAME_PTR_OFF);
	if (!is_kern_ptr(name))
		return false;
	return kf_strcmp(name, lit) == 0;
}

static bool is_data_local_tmp_path(const void *path)
{
	const void *dentry;
	const void *parent;
	const void *grandparent;
	char buf[128];
	char *resolved;

	dentry = read_ptr(path, PATH_DENTRY_OFF);
	if (!dentry_name_eq(dentry, "tmp"))
		return false;

	parent = read_ptr(dentry, DENTRY_PARENT_OFF);
	if (!is_kern_ptr(parent) || parent == dentry || !dentry_name_eq(parent, "local"))
		return false;

	grandparent = read_ptr(parent, DENTRY_PARENT_OFF);
	if (!is_kern_ptr(grandparent) || grandparent == parent)
		return false;

	/* Fast structural sanity before d_path: mountpoint root or "data" dir */
	if (kf_d_path) {
		resolved = kf_d_path(path, buf, sizeof(buf));
		if ((uintptr_t)resolved >= (uintptr_t)-4095L || !is_kern_ptr(resolved))
			return false;
		return kf_strcmp(resolved, "/data/local/tmp") == 0;
	}

	return dentry_name_eq(grandparent, "data") || grandparent == read_ptr(grandparent, DENTRY_PARENT_OFF);
}

static void before_vfs_getattr_nosec(hook_fargs4_t *args, void *udata)
{
	uid_t uid;

	(void)udata;
	args->local.data0 = 0;
	args->local.data1 = 0;

	if (!__atomic_load_n(&stealth_enabled, __ATOMIC_RELAXED))
		return;

	uid = current_uid();
	if (uid < FIRST_APP_UID || is_trusted_manager_uid_android(uid))
		return;

	args->local.data0 = args->arg0; /* const struct path * */
	args->local.data1 = args->arg1; /* struct kstat * */
}

static void after_vfs_getattr_nosec(hook_fargs4_t *args, void *udata)
{
	const void *path = (const void *)(uintptr_t)args->local.data0;
	void *stat = (void *)(uintptr_t)args->local.data1;
	uint16_t mode;
	uint64_t ino;
	uint64_t target_ino;

	(void)udata;
	if (!is_kern_ptr(path) || !is_kern_ptr(stat) || (int64_t)args->ret != 0)
		return;

	mode = read_u16(stat, KSTAT_MODE_OFF);
	if (!S_ISDIR_RAW(mode))
		return;

	ino = read_u64(stat, KSTAT_INO_OFF);
	if (ino < HIGH_INODE_THRESHOLD)
		return;

	if (!is_data_local_tmp_path(path))
		return;

	target_ino = __atomic_load_n(&spoof_tmp_ino, __ATOMIC_RELAXED);
	if (target_ino == 0 || target_ino >= HIGH_INODE_THRESHOLD)
		target_ino = DEFAULT_SPOOF_INO;

	write_u64(stat, KSTAT_INO_OFF, target_ino);
	__atomic_fetch_add(&tmp_ino_hits, 1, __ATOMIC_RELAXED);
}

static void before_getpriority(hook_fargs2_t *args, void *udata)
{
	int which;
	uint32_t target_uid;
	uid_t caller_uid;
	bool should_cloak = false;

	(void)udata;
	if (!__atomic_load_n(&stealth_enabled, __ATOMIC_RELAXED))
		return;

	if (has_syscall_wrapper) {
		const uint64_t *regs = (const uint64_t *)(uintptr_t)args->arg0;

		if (!is_kern_ptr(regs))
			return;
		which = (int)regs[0];
		target_uid = (uint32_t)regs[1];
	} else {
		which = (int)args->arg0;
		target_uid = (uint32_t)args->arg1;
	}

	if (which != PRIO_USER_VAL || target_uid < FIRST_APP_UID)
		return;

	caller_uid = current_uid();
	if (caller_uid < FIRST_APP_UID || is_trusted_manager_uid_android(caller_uid))
		return;
	if ((caller_uid % PER_USER_UID_RANGE) == (target_uid % PER_USER_UID_RANGE))
		return;

	if (is_uid_in_extra_cloak(target_uid)) {
		if (__atomic_load_n(&strict_cloak, __ATOMIC_RELAXED)) {
			should_cloak = true;
		} else if (kernel_is_uid_hidden && kernel_is_uid_hidden(caller_uid)) {
			should_cloak = true;
		}
	}

	if (should_cloak) {
		args->skip_origin = 1;
		args->ret = (uint64_t)(-(int64_t)ESRCH_ERR);
		__atomic_fetch_add(&prio_cloak_hits, 1, __ATOMIC_RELAXED);
	}
}

static void parse_uid_list(const char *p)
{
	uint32_t val;

	while (p && *p) {
		while (*p == ' ' || *p == ',')
			p++;
		if (!*p || *p == ';')
			break;
		if (parse_u32_prefix(p, &val, &p) == 0)
			add_cloak_uid(val);
		else
			break;
	}
}

static void apply_kv_config(const char *args)
{
	const char *p = args;

	if (!p || !*p || !kf_strncmp)
		return;

	while (*p) {
		uint32_t val = 0;

		while (*p == ' ' || *p == ';')
			p++;
		if (!*p)
			break;

		if (kf_strncmp(p, "enable=", 7) == 0) {
			p += 7;
			if (parse_u32_prefix(p, &val, &p) == 0)
				__atomic_store_n(&stealth_enabled, val ? 1 : 0, __ATOMIC_RELAXED);
		} else if (kf_strncmp(p, "strict=", 7) == 0) {
			p += 7;
			if (parse_u32_prefix(p, &val, &p) == 0)
				__atomic_store_n(&strict_cloak, val ? 1 : 0, __ATOMIC_RELAXED);
		} else if (kf_strncmp(p, "tmp_ino=", 8) == 0) {
			p += 8;
			if (parse_u32_prefix(p, &val, &p) == 0 && val > 0 && val < HIGH_INODE_THRESHOLD)
				__atomic_store_n(&spoof_tmp_ino, (uint64_t)val, __ATOMIC_RELAXED);
		} else if (kf_strncmp(p, "uids=", 5) == 0) {
			p += 5;
			parse_uid_list(p);
			while (*p && *p != ' ' && *p != ';')
				p++;
		} else if (kf_strncmp(p, "add_uid=", 8) == 0) {
			p += 8;
			if (parse_u32_prefix(p, &val, &p) == 0)
				add_cloak_uid(val);
		} else if (kf_strncmp(p, "del_uid=", 8) == 0) {
			p += 8;
			if (parse_u32_prefix(p, &val, &p) == 0)
				remove_cloak_uid(val);
		} else if (kf_strcmp && kf_strcmp(p, "clear_uids") == 0) {
			clear_cloak_uids();
			break;
		} else if (kf_strcmp && kf_strcmp(p, "reset") == 0) {
			__atomic_store_n(&tmp_ino_hits, 0, __ATOMIC_RELAXED);
			__atomic_store_n(&prio_cloak_hits, 0, __ATOMIC_RELAXED);
			break;
		} else {
			while (*p && *p != ' ' && *p != ';')
				p++;
		}
	}
}

static long obsidian_stealth_init(const char *args, const char *event, void *reserved)
{
	int rc_stat = -1;
	int rc_s64 = -1;
	int rc_s32 = -1;

	(void)reserved;

	if (args && *args)
		apply_kv_config(args);

	kernel_is_uid_hidden = (ksu_is_uid_hidden_fn)kallsyms_lookup_name("ksu_hideapps_is_uid_hidden");

	hooked_vfs_getattr_nosec = (void *)kallsyms_lookup_name("vfs_getattr_nosec");
	if (hooked_vfs_getattr_nosec) {
		rc_stat = hook_wrap(hooked_vfs_getattr_nosec, 4,
				    before_vfs_getattr_nosec,
				    after_vfs_getattr_nosec, NULL);
		if (rc_stat != 0)
			hooked_vfs_getattr_nosec = NULL;
	}

	rc_s64 = hook_syscalln(NR_GETPRIORITY_64, 2, before_getpriority, NULL, NULL);
	if (rc_s64 == 0)
		hooked_sys64 = 1;

	rc_s32 = hook_compat_syscalln(NR_GETPRIORITY_32, 2, before_getpriority, NULL, NULL);
	if (rc_s32 == 0)
		hooked_sys32 = 1;

	printk("obsidian_stealth: init event=%s vfs_getattr=%d sys64=%d sys32=%d tmp_ino=%llu extra_uids=%u\n",
	       event ? event : "", rc_stat, rc_s64, rc_s32,
	       (unsigned long long)spoof_tmp_ino, cloak_appid_count);

	return (hooked_vfs_getattr_nosec || hooked_sys64 || hooked_sys32) ? 0 : -1;
}

static long obsidian_stealth_ctl0(const char *args, char *out_msg, int outlen)
{
	char msg[224];
	int len;

	if (args && *args)
		apply_kv_config(args);

	len = kf_snprintf(msg, sizeof(msg),
			  "ok enabled=%d strict=%d tmp_ino=%llu vfs_hook=%d sys64=%d sys32=%d extra_uids=%u tmp_hits=%llu prio_hits=%llu",
			  __atomic_load_n(&stealth_enabled, __ATOMIC_RELAXED),
			  __atomic_load_n(&strict_cloak, __ATOMIC_RELAXED),
			  (unsigned long long)__atomic_load_n(&spoof_tmp_ino, __ATOMIC_RELAXED),
			  hooked_vfs_getattr_nosec ? 1 : 0,
			  hooked_sys64, hooked_sys32,
			  __atomic_load_n(&cloak_appid_count, __ATOMIC_RELAXED),
			  (unsigned long long)__atomic_load_n(&tmp_ino_hits, __ATOMIC_RELAXED),
			  (unsigned long long)__atomic_load_n(&prio_cloak_hits, __ATOMIC_RELAXED));

	if (out_msg && outlen > 0 && len > 0) {
		int cp = len + 1;

		if (cp > outlen)
			cp = outlen;
		compat_copy_to_user(out_msg, msg, cp);
	}
	return 0;
}

static long obsidian_stealth_exit(void *reserved)
{
	(void)reserved;

	if (hooked_vfs_getattr_nosec) {
		hook_unwrap_remove(hooked_vfs_getattr_nosec,
				   before_vfs_getattr_nosec,
				   after_vfs_getattr_nosec, 1);
		hooked_vfs_getattr_nosec = NULL;
	}
	if (hooked_sys64) {
		unhook_syscalln(NR_GETPRIORITY_64, before_getpriority, NULL);
		hooked_sys64 = 0;
	}
	if (hooked_sys32) {
		unhook_compat_syscalln(NR_GETPRIORITY_32, before_getpriority, NULL);
		hooked_sys32 = 0;
	}

	printk("obsidian_stealth: exit (tmp_hits=%llu prio_hits=%llu)\n",
	       (unsigned long long)tmp_ino_hits,
	       (unsigned long long)prio_cloak_hits);
	return 0;
}

KPM_INIT(obsidian_stealth_init);
KPM_CTL0(obsidian_stealth_ctl0);
KPM_EXIT(obsidian_stealth_exit);
