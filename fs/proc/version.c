// SPDX-License-Identifier: GPL-2.0
#include <linux/fs.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/proc_fs.h>
#include <linux/rwsem.h>
#include <linux/seq_file.h>
#include <linux/string.h>
#include <linux/utsname.h>
#include <linux/ksu_hideapps.h>

static int version_proc_show(struct seq_file *m, void *v)
{
	if (ksu_hideapps_is_current_hidden(KSU_HIDEAPP_FLAG_KALLSYMS_UNAME_HIDE)) {
		char sys[__NEW_UTS_LEN + 1];
		char rel[__NEW_UTS_LEN + 1];
		char ver[__NEW_UTS_LEN + 1];

		down_read(&uts_sem);
		strscpy(sys, utsname()->sysname, sizeof(sys));
		strscpy(rel, utsname()->release, sizeof(rel));
		strscpy(ver, utsname()->version, sizeof(ver));
		up_read(&uts_sem);

		ksu_hideapps_sanitize_uts(rel, sizeof(rel), ver, sizeof(ver));
		seq_printf(m,
			"%s version %s (build-user@build-host) (Android clang version 18.0.0) %s\n",
			sys, rel, ver);
		return 0;
	}

	seq_printf(m, linux_proc_banner,
		utsname()->sysname,
		utsname()->release,
		utsname()->version);
	return 0;
}

static int version_proc_open(struct inode *inode, struct file *file)
{
	return single_open(file, version_proc_show, NULL);
}

static const struct file_operations version_proc_fops = {
	.open		= version_proc_open,
	.read		= seq_read,
	.llseek		= seq_lseek,
	.release	= single_release,
};

static int __init proc_version_init(void)
{
	proc_create("version", 0, NULL, &version_proc_fops);
	return 0;
}
fs_initcall(proc_version_init);
