/* SPDX-License-Identifier: GPL-2.0 */
/*
 * KazeSU Native 4.14 KPM Runtime Smoke-Test Module (kpm_selftest.kpm)
 *
 * Uses the exact KernelPatch v0.14.0 binary ABI (DATA pointers for printk /
 * kallsyms_lookup_name / kf_*, hook_fargs0_t layout, .kpm.info / .kpm.init /
 * .kpm.exit / .kpm.ctl0 pointer sections, kstorage, and SukiSU super_access).
 */

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

/* --- Exact KernelPatch v0.14.0 section macros --- */
#define __kpm_used __attribute__((used))
#define __kpm_sec(s) __attribute__((section(s)))

#define KPM_INFO(k, v) \
	static const char __kpm_info_##k[] __kpm_used __kpm_sec(".kpm.info") = #k "=" v

KPM_INFO(name, "kpm_selftest");
KPM_INFO(version, "1.0.0");
KPM_INFO(license, "GPL v2");
KPM_INFO(author, "KazeSU-4.14");
KPM_INFO(description, "Native 4.14 KPM Runtime Self-Test (hook_wrap + super_access + kstorage + ctl0)");

typedef long (*initcall_t)(const char *args, const char *event, void *reserved);
typedef long (*exitcall_t)(void *reserved);
typedef long (*ctl0call_t)(const char *args, char *out_msg, int outlen);

#define KPM_INIT(fn) static initcall_t __kpm_init __kpm_used __kpm_sec(".kpm.init") = (fn)
#define KPM_EXIT(fn) static exitcall_t __kpm_exit __kpm_used __kpm_sec(".kpm.exit") = (fn)
#define KPM_CTL0(fn) static ctl0call_t __kpm_ctl0 __kpm_used __kpm_sec(".kpm.ctl0") = (fn)

/* --- Exact KernelPatch v0.14.0 hook_fargs0_t binary layout --- */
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
} hook_fargs0_t;

/* --- Imported KernelPatch v0.14.0 DATA & FUNC symbols --- */
extern uint32_t kver;
extern uint32_t kpver;
extern int has_syscall_wrapper;
extern int (*printk)(const char *fmt, ...);
extern unsigned long (*kallsyms_lookup_name)(const char *name);
extern int (*kf_strcmp)(const char *cs, const char *ct);
extern int (*kf_snprintf)(char *buf, size_t size, const char *fmt, ...);

extern int32_t hook_wrap(void *func, int32_t argno, void *before, void *after, void *udata);
extern void hook_unwrap_remove(void *func, void *before, void *after, int remove);
extern int write_kstorage(int gid, long did, void *data, int offset, int len, bool is_user);
extern int read_kstorage(int gid, long did, void *out_data, int offset, int max_len, bool is_user);
extern int remove_kstorage(int gid, long did);
extern int sukisu_super_access(const char *struct_name, const char *member_name,
			       size_t *out_offset, size_t *out_size);
extern int compat_copy_to_user(void *to, const void *from, int n);

/* --- Runtime test state --- */
static void *hooked_getpid;
static volatile uint64_t before_hits;
static volatile uint64_t after_hits;
static volatile uint64_t local_match_hits;
static size_t thread_pid_off;
static size_t thread_pid_sz;
static int kstorage_ok;

static void before_getpid(hook_fargs0_t *args, void *udata)
{
	(void)udata;
	__atomic_fetch_add(&before_hits, 1, __ATOMIC_RELAXED);
	args->local.data0 = 0x5A5AA5A512345678ULL;
}

static void after_getpid(hook_fargs0_t *args, void *udata)
{
	(void)udata;
	__atomic_fetch_add(&after_hits, 1, __ATOMIC_RELAXED);
	if (args->local.data0 == 0x5A5AA5A512345678ULL)
		__atomic_fetch_add(&local_match_hits, 1, __ATOMIC_RELAXED);
}

static long selftest_init(const char *args, const char *event, void *reserved)
{
	uint64_t ks_in = 0xCAFEBABE11223344ULL;
	uint64_t ks_out = 0;
	int rc;

	(void)reserved;

	printk("kpm_selftest: init event=%s args=%s kver=0x%x kpver=0x%x wrapper=%d\n",
	       event ? event : "", args ? args : "", kver, kpver, has_syscall_wrapper);

	/* Test 1: SukiSU dynamic struct offset access */
	rc = sukisu_super_access("task_struct", "thread_pid",
				 &thread_pid_off, &thread_pid_sz);
	printk("kpm_selftest: super_access(task_struct.thread_pid) rc=%d off=%zu sz=%zu\n",
	       rc, thread_pid_off, thread_pid_sz);

	/* Test 2: kstorage write/read/remove */
	kstorage_ok = 0;
	if (write_kstorage(77, 1, &ks_in, 0, sizeof(ks_in), false) == sizeof(ks_in) &&
	    read_kstorage(77, 1, &ks_out, 0, sizeof(ks_out), false) == sizeof(ks_out) &&
	    ks_out == ks_in) {
		kstorage_ok = 1;
	}
	remove_kstorage(77, 1);
	printk("kpm_selftest: kstorage roundtrip=%s\n", kstorage_ok ? "OK" : "FAIL");

	/* Test 3: Inline hook_wrap on sys_getpid (0-arg benign syscall) */
	hooked_getpid = (void *)kallsyms_lookup_name("sys_getpid");
	if (hooked_getpid) {
		rc = hook_wrap(hooked_getpid, 0, before_getpid, after_getpid, NULL);
		printk("kpm_selftest: hook_wrap(sys_getpid=%p) rc=%d\n", hooked_getpid, rc);
		if (rc != 0)
			hooked_getpid = NULL;
	} else {
		printk("kpm_selftest: sys_getpid lookup returned NULL\n");
	}

	return 0;
}

static long selftest_ctl0(const char *args, char *out_msg, int outlen)
{
	char msg[192];
	int len;

	if (args && kf_strcmp && kf_strcmp(args, "reset") == 0) {
		before_hits = 0;
		after_hits = 0;
		local_match_hits = 0;
		printk("kpm_selftest: counters reset\n");
		return 0;
	}

	len = kf_snprintf(msg, sizeof(msg),
			  "ok kver=0x%x kpver=0x%x thread_pid=%zu/%zu ks=%d hits=%llu/%llu/%llu",
			  kver, kpver, thread_pid_off, thread_pid_sz, kstorage_ok,
			  (unsigned long long)before_hits,
			  (unsigned long long)after_hits,
			  (unsigned long long)local_match_hits);
	printk("kpm_selftest: ctl0(%s) -> %s\n", args ? args : "", msg);
	if (out_msg && outlen > 0) {
		int cp = len + 1;

		if (cp > outlen)
			cp = outlen;
		compat_copy_to_user(out_msg, msg, cp);
	}
	return 0;
}

static long selftest_exit(void *reserved)
{
	(void)reserved;
	if (hooked_getpid) {
		hook_unwrap_remove(hooked_getpid, before_getpid, after_getpid, 1);
		hooked_getpid = NULL;
	}
	printk("kpm_selftest: exit cleanly (hits before=%llu after=%llu local_ok=%llu)\n",
	       (unsigned long long)before_hits,
	       (unsigned long long)after_hits,
	       (unsigned long long)local_match_hits);
	return 0;
}

KPM_INIT(selftest_init);
KPM_CTL0(selftest_ctl0);
KPM_EXIT(selftest_exit);
