// SPDX-License-Identifier: GPL-2.0
#include <linux/fs.h>
#include <linux/init.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/string.h>
#include <linux/ksu_hideapps.h>
#include <asm/setup.h>
#ifdef CONFIG_KSU_SUSFS_SPOOF_CMDLINE_OR_BOOTCONFIG
#include <linux/jump_label.h>
#endif

#ifdef CONFIG_KSU_SUSFS_SPOOF_CMDLINE_OR_BOOTCONFIG
extern struct static_key_false susfs_is_fake_cmdline_or_bootconfig_buffer_set;
extern void susfs_spoof_cmdline_or_bootconfig(struct seq_file *m);
#endif

#if defined(CONFIG_INITRAMFS_IGNORE_SKIP_FLAG) || \
    defined(CONFIG_PROC_CMDLINE_APPEND_ANDROID_FORCE_NORMAL_BOOT)
#define INITRAMFS_STR_FIND "skip_initramf"
#endif

#ifdef CONFIG_INITRAMFS_IGNORE_SKIP_FLAG
#define INITRAMFS_STR_REPLACE "want_initramf"
#define INITRAMFS_STR_LEN (sizeof(INITRAMFS_STR_FIND) - 1)
#endif

#ifdef CONFIG_PROC_CMDLINE_APPEND_ANDROID_FORCE_NORMAL_BOOT
#define ANDROID_FORCE_NORMAL_BOOT_STR "androidboot.force_normal_boot=1"
#endif

static char proc_command_line[COMMAND_LINE_SIZE];

static void proc_command_line_init(void) {
#ifdef CONFIG_INITRAMFS_IGNORE_SKIP_FLAG
	char *offset_addr;
#endif
#ifdef CONFIG_PROC_CMDLINE_APPEND_ANDROID_FORCE_NORMAL_BOOT
	char *proc_command_line_tail;
#endif

	strcpy(proc_command_line, saved_command_line);

#ifdef CONFIG_INITRAMFS_IGNORE_SKIP_FLAG
	offset_addr = strstr(proc_command_line, INITRAMFS_STR_FIND);
	if (offset_addr)
		memcpy(offset_addr, INITRAMFS_STR_REPLACE, INITRAMFS_STR_LEN);
#endif


#ifdef CONFIG_PROC_CMDLINE_APPEND_ANDROID_FORCE_NORMAL_BOOT
	if (strstr(saved_command_line, INITRAMFS_STR_FIND)) {
		// point proc_command_line_tail to the null terminator of the cmdline
		proc_command_line_tail = proc_command_line + strlen(proc_command_line);
		memcpy(proc_command_line_tail, " ", 1);
		memcpy(proc_command_line_tail + 1, ANDROID_FORCE_NORMAL_BOOT_STR,
                        sizeof(ANDROID_FORCE_NORMAL_BOOT_STR));
	}
#endif
}

static void ksu_hideapp_show_sanitized_cmdline(struct seq_file *m)
{
	static const struct {
		const char *match;
		const char *replace;
	} replacements[] = {
		{ "androidboot.verifiedbootstate=orange", "androidboot.verifiedbootstate=green" },
		{ "androidboot.verifiedbootstate=yellow", "androidboot.verifiedbootstate=green" },
		{ "androidboot.verifiedbootstate=red", "androidboot.verifiedbootstate=green" },
		{ "androidboot.vbmeta.device_state=unlocked", "androidboot.vbmeta.device_state=locked" },
		{ "androidboot.flash.locked=0", "androidboot.flash.locked=1" },
		{ "androidboot.veritymode=disabled", "androidboot.veritymode=enforcing" },
		{ "androidboot.veritymode=logging", "androidboot.veritymode=enforcing" },
		{ "androidboot.veritymode=eio", "androidboot.veritymode=enforcing" },
		{ "androidboot.warranty_bit=1", "androidboot.warranty_bit=0" },
		{ "androidboot.secboot=disabled", "androidboot.secboot=enabled" },
	};
	const char *p = proc_command_line;

	while (*p) {
		const char *tok_start = p;
		size_t tok_len, i;
		const char *rep = NULL;

		while (*p && *p != ' ')
			p++;
		tok_len = (size_t)(p - tok_start);

		for (i = 0; i < ARRAY_SIZE(replacements); i++) {
			size_t mlen = strlen(replacements[i].match);

			if (tok_len == mlen && !memcmp(tok_start, replacements[i].match, mlen)) {
				rep = replacements[i].replace;
				break;
			}
		}

		if (rep)
			seq_puts(m, rep);
		else if (tok_len)
			seq_write(m, tok_start, tok_len);

		while (*p == ' ') {
			seq_putc(m, ' ');
			p++;
		}
	}
	seq_putc(m, '\n');
}

static int cmdline_proc_show(struct seq_file *m, void *v)
{
#ifdef CONFIG_KSU_SUSFS_SPOOF_CMDLINE_OR_BOOTCONFIG
	if (static_branch_likely(&susfs_is_fake_cmdline_or_bootconfig_buffer_set)) {
		if (saved_command_line) {
			susfs_spoof_cmdline_or_bootconfig(m);
			return 0;
		}
	}
#endif
	if (ksu_hideapps_is_current_hidden(KSU_HIDEAPP_FLAG_CMDLINE_SANITIZE)) {
		ksu_hideapp_show_sanitized_cmdline(m);
		return 0;
	}
	seq_printf(m, "%s\n", proc_command_line);
	return 0;
}

static int cmdline_proc_open(struct inode *inode, struct file *file)
{
	return single_open(file, cmdline_proc_show, NULL);
}

static const struct file_operations cmdline_proc_fops = {
	.open		= cmdline_proc_open,
	.read		= seq_read,
	.llseek		= seq_lseek,
	.release	= single_release,
};

static int __init proc_cmdline_init(void)
{
	proc_command_line_init();

	proc_create("cmdline", 0, NULL, &cmdline_proc_fops);
	return 0;
}
fs_initcall(proc_cmdline_init);
