# KazeSU 4.14 Complete Kernel Patch Suite (All-in-One)

حزمة باتشات متكاملة ومحمولة (Portable) لتطبيق **جميع تعديلات الكيرنل دفعةً واحدة** على هذا السورس أو على **أي سورس كيرنل Linux 4.14 ARM64 آخر**.

---

## ماذا تشمل الحزمة؟

| المكوّن | الملف | الوصف |
| --- | --- | --- |
| **ملف باتش واحد شامل للكيرنل** | `kazesu-kernel-4.14-complete.patch` | يجمع جميع التعديلات الـ 25 في ملف unified patch واحد جاهز لـ `git apply` / `patch -p1` |
| **مثبّت ذكي شامل بأمر واحد** | `apply-kazesu-all-in-one.sh` | يطبّق كل الباتشات تلقائياً (idempotent + fuzzy/3-way fallback) + يثبّت `SUSFS`/`NoMount` على السورسات الخام + يربط `KernelSU/` + يدمج خيارات `defconfig` + يفحص النتيجة |
| **وحدة 01 — Manual Hooks & Boot Fix** | `modules/01-kazesu-manual-hooks.patch` | هوكات KazeSU v1.0.1+ اليدوية (`exec/open/stat/read_write/sys/reboot/input`) + `Makefile` + `child->ptrace_message = 0` لـ Android 17 / Zygisk |
| **وحدة 02 — Hideapps SU & SUSFS** | `modules/02-hideapps-su-stealth.patch` | إخفاء التطبيقات per-UID (`ksu_hideapps.h`, `proc/base.c`, `proc/cmdline.c`, `proc_namespace.c`, `fs/susfs.c`) |
| **وحدة 03 — True Stock SELinux Hide** | `modules/03-selinux-true-stock-and-adbroot.patch` | لقطة `selinux_state` أصلية حقيقية (`selinux_ksu_capture_stock_state`) + `hashtab_unlink()` + تنظيف أنواع `adbroot*` في RisingOS/LineageOS لإخفاء كامل في Duck Detector |
| **وحدة 04 — KPM Stealth & KazeMount** | `modules/04-kpm-kallsyms-stealth-and-nomount.patch` | إخفاء رموز `kpm_`/`kp_`/`sukisu_`/`do_kpm` من `/proc/kallsyms` + إصلاح `fs/nomount/nomount.c` |
| **وحدة 05 — Defconfig Fragment** | `modules/05-defconfig-kazesu-kpm-susfs.fragment` | خيارات `CONFIG_KSU`, `CONFIG_KSU_MANUAL_HOOK`, `CONFIG_KPM=y`, جميع خيارات `SUSFS v2.4.0` الـ 10, `CONFIG_NOMOUNT=y` |
| **وحدة 06 — KazeSU + Native 4.14 KPM Driver** | `modules/06-kazesu-driver-4.14.patch` | كامل تعديلات `KernelSU/kernel/` بما فيها محرك **KPM الأصلي لـ 4.14** (`kpm_loader.c`, `kpm_hook.c`, `kpm_transit.S`, `kp_compat.c`), وإصلاح `set_fs(USER_DS)` لـ ARM64 PAN+UAO |
| **وحدة 07 — KazeZygisk Fixes** | `modules/07-kazezygisk-4.14.patch` | إصلاحات `BuiltZygisk` (`lsetxattr`/`chmod` المباشر بدون `chcon`, إخفاء `kaze_mount`, قواعد `sepolicy.rule` لـ `ksu`) |
| **ملفات مستقلة (`standalone/`)** | `standalone/fs/susfs.c`, `standalone/fs/nomount/`, `standalone/include/linux/` | تُستخدم تلقائياً عند النقل إلى سورس 4.14 خام لا يحتوي على SUSFS أو NoMount مسبقاً |

---

## طريقة الاستخدام

### 1. تطبيق الكل دفعة واحدة بأمر واحد (مُوصى به لأي كيرنل 4.14)

```bash
# تجربة آمنة أولاً بدون تعديل أي ملف (Dry-Run)
bash patches/kazesu-4.14-complete/apply-kazesu-all-in-one.sh /path/to/kernel \
    --defconfig arch/arm64/configs/your_device_defconfig --dry-run

# التطبيق الفعلي الشامل (الباتشات + KernelSU + KPM + SUSFS + NoMount + defconfig + فحص التحقق)
bash patches/kazesu-4.14-complete/apply-kazesu-all-in-one.sh /path/to/kernel \
    --defconfig arch/arm64/configs/your_device_defconfig
```

### 2. تطبيق ملف الباتش الواحد مباشرةً (على نفس السورس أو سورس مطابق)

```bash
cd /path/to/kernel
git apply --check patches/kazesu-4.14-complete/kazesu-kernel-4.14-complete.patch
git apply patches/kazesu-4.14-complete/kazesu-kernel-4.14-complete.patch
```

### 3. فحص أي سورس كيرنل أو التراجع عن التطبيق

```bash
# فحص جميع الهوكات والرموز فقط
bash patches/kazesu-4.14-complete/apply-kazesu-all-in-one.sh /path/to/kernel --verify-only

# التراجع الكامل عن باتشات الكيرنل
bash patches/kazesu-4.14-complete/apply-kazesu-all-in-one.sh /path/to/kernel --reverse
```
