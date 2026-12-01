# Obsidian Kernel — Xiaomi `miatoll` (Qualcomm SM7125 / SM6250)

> **Language / اللغة:** [English](#english) · [العربية](#العربية)

A customized Linux `4.14.357` kernel for Xiaomi Snapdragon 720G (`atoll` / `miatoll`) devices by **AbdoElbanaa**, built with LLVM/Clang ThinLTO + Polly and integrated with **Obsidian AI Engine**, **14 CPUFreq Governors**, **KazeSU** (`v1.0.2-35070-obsidian`, UAPI 7), **SUSFS v2.4.0**, **NoMount**, **Native ARM64 KPM**, **Hideapps SU (ABI v3)**, hardware **WLED5 Anti-Flicker DC Dimming**, **KCAL**, and hardware **Bypass Charging**.

---

<a name="english"></a>

## English

### Supported Devices (`miatoll`)
Configured in [`AnyKernel3/anykernel.sh`](AnyKernel3/anykernel.sh) for **Android 11 – 17** (`supported.versions=11-17`):
- **Redmi Note 9 Pro** (`joyeuse`)
- **Redmi Note 9S** (`curtana`)
- **Redmi Note 9 Pro Max** (`excalibur`)
- **POCO M2 Pro** (`gram`)

---

### Core Architecture & Compiler Stack
- **Kernel Base:** Linux `4.14.357` (`CONFIG_LOCALVERSION="-Obsidian-v1"`)
- **Unified Kernel Identity:** `CONFIG_FAKE_UNAME_5_15=y` exporting `5.15.207-Obsidian` consistently across `uname()` and `/proc/version`
- **Toolchain & Optimizations:** LLVM/Clang 20 (`r547379` / Neutron Clang via `build.sh`) with `LLVM=1`, `LLVM_IAS=1`, `CONFIG_LTO_CLANG=y`, `CONFIG_THINLTO=y`, `CONFIG_LLVM_POLLY=y`, `CONFIG_CC_OPTIMIZE_FOR_PERFORMANCE=y`, `CONFIG_LD_DEAD_CODE_DATA_ELIMINATION=y`
- **Kernel Hardening:** `CONFIG_SHADOW_CALL_STACK=y`, `CONFIG_CC_STACKPROTECTOR_STRONG=y`, `CONFIG_SLAB_FREELIST_RANDOM=y`, `CONFIG_SLAB_FREELIST_HARDENED=y`, `CONFIG_ARM64_SW_TTBR0_PAN=y`, `CONFIG_ARM64_SSBD=y`

---

### Features Overview

#### 1. Obsidian AI Engine & Companion App
- **In-Kernel Real-Time Workload Classifier** (`CONFIG_OBSIDIAN_AI_ENGINE=y` in `kernel/sched/obsidian_ai.c`):
  - Fixed-point `Q10` neural feature extraction & classifier tracking PELT/RT scheduler load, LITTLE/BIG cluster frequencies, Adreno 618 GPU load (`kgsl_pwrctrl.c`), touch activity, `PSI` pressure, and predictive thermal gradient (`dT/dt`) with skin/chassis thermal sensor separation (`quiet-therm-usr`, `sdm-skin-therm-usr`, `chg-skin-therm-usr` vs CPU/GPU die sensors).
  - Automatically pauses sampling on screen-off via `msm_drm_register_client` for zero idle battery drain.
  - Exposes live telemetry and tunables under `/sys/kernel/obsidian_ai/`:
    - Read/Write: `enabled`, `mode`, `sample_interval_ms`, `hysteresis_ms`, `override_class`, `weights`
    - Read-Only: `features`, `state` (with `sysfs_notify`), `stats`
- **Companion Controller:** [Obsidian Studio](https://github.com/AbdoAhmedElbanaa/ObsidianStudio) (`com.abdoelbanaa.obsidianstudio`) for live CPU/GPU telemetry, governor/hardware tuning, battery analytics, per-app profiles, and Obsidian AI calibration.

#### 2. Scheduler & 14 Built-in CPUFreq Governors
- **Scheduler Stack:** `SCHED_CASS=y`, `CONFIG_DEFAULT_USE_ENERGY_AWARE=y` (EAS), `PELT` (`CONFIG_PELT_UTIL_HALFLIFE_16=y`), `CONFIG_SCHED_TUNE=y`, `CONFIG_UCLAMP_TASK=y`, `CONFIG_UCLAMP_TASK_GROUP=y`, `CONFIG_MSM_PERFORMANCE=y` (with `CONFIG_SCHED_WALT` and `CONFIG_CPU_BOOST` disabled cleanly to avoid heat spikes and frequency stuck issues), plus `Cambyses` scheduler updates (`kernel/sched/features.h`) and custom `CONFIG_CPUSET_ASSIST=y` pin mappings.
- **14 CPUFreq Governors** (`schedutil` default, per-policy `policy0` LITTLE / `policy6` BIG tunables under `/sys/devices/system/cpu/cpufreq/policy*/<governor>/`):
  - **Custom Scheduler-Driven (`kernel/sched/`, PELT/SchedTune/UCLAMP + `fast_switch`):**
    - `gaming` — Low-latency gaming with `hispeed_freq`, `floor_freq`, `frame_hold_us`, `util_margin`, and one-shot boost trigger
    - `devkit` — Sustained compile/programming workloads (`EMA` smoothing, `sustained_freq`, `sustained_load`, `turbo_load`, `turbo_hold_us`)
    - `schedhorizon` — Two-tier daily balance (`efficient_freq`, `up_delay`, `hispeed_freq`)
    - `pixutil` — Pixel-style UI responsiveness (`rt_freq_boost`, `hispeed_freq`)
    - `schedsave` — Battery-focused scaling with `soft_max_freq` and `overload_threshold` escape
  - **Custom DBS Polling (`drivers/cpufreq/`):**
    - `elementalx` — Classic responsive/battery balance (`gboost`, `active_floor_freq`, `up_threshold`, `down_differential`)
    - `alucard` — Dual-regime OPP frequency step-pumping (`freq_responsiveness`, inc/dec thresholds & pump steps)
  - **Built-in Standard Governors:** `schedutil` (default), `interactive` (updated `dynamic_switching` API), `ondemand`, `conservative`, `performance`, `powersave`, `userspace`

#### 3. Root, Modules, SELinux & Process Isolation
- **KazeSU (`v1.0.2-35070-obsidian`, UAPI 7)** from [FinalEditing/KazeSU](https://github.com/FinalEditing/KazeSU):
  - Manual-hook integration (`CONFIG_KSU_MANUAL_HOOK=y`, `CONFIG_KSU_MANUAL_SU=y`, `CONFIG_KSU_STEALTH=y`, no `KPROBES` dependency)
  - **Native 4.14 ARM64 KPM Runtime (`CONFIG_KPM=y`)** with KPM symbol hiding in `kernel/kallsyms.c`
  - **Pinned KazeSU Manager Verification:**
    - Package: `com.kazesu.manager`
    - Signature Size: `0x33f` (831 bytes)
    - Certificate SHA-256: `72896f9683e18a2077e085d9c57984ee3d869796fea73cdce4c20434aad49245`
- **SUSFS v2.4.0** (`CONFIG_KSU_SUSFS=y` with all 11 sub-options enabled: `SUS_PATH`, `SUS_MOUNT`, `SUS_KSTAT`, `SPOOF_UNAME`, `ENABLE_LOG`, `HIDE_KSU_SUSFS_SYMBOLS`, `SPOOF_CMDLINE_OR_BOOTCONFIG`, `OPEN_REDIRECT`, `SUS_MAP`, `PRIORITY_UID_FILTER`)
- **NoMount VFS Path Redirection (`CONFIG_NOMOUNT=y`, v22)** built directly into kernel with fast UID bypass integration for Hideapps SU
- **Hideapps SU (ABI v3)** (`KernelSU/kernel/extension/hideapps.c`):
  - Per-app isolation profiles (`BANKING`, `GAMING`, `LIGHT`, `CUSTOM`) across 12 isolation flags
  - Kernel-enforced FUSE/SDCardFS & VFS name guard (`fs/namei.c`, `fs/readdir.c`) hiding `Android/{data,obb,media}/<pkg>` and custom storage paths (e.g. `/sdcard/MT2`) for isolated scopes
  - Companion Cloak, Custom Paths, Smart Detector, procfs/cgroup/cpuset/maps/smaps/mountinfo/stat/`PRIO_USER`/`TracerPid` isolation
- **SELinux Policy-State Masking:** Synchronized `selinux_kernel_status_page` (`sequence=2`, `policyload=1`) aligned with `avc_ss_reset` (`avd.seqno=1`), clean rejection of non-stock KSU contexts, and consistent enforcement visibility across hidden scopes

#### 4. Memory, Compression, Filesystems & Networking
- **Memory & ZRAM:** `CONFIG_ZRAM=y` (`lz4` default + `CONFIG_ZRAM_ENTROPY=y`), atomic read-modify-write avoidance on ZRAM slot unlock, `lz4hc_compress.c` wild-copy guard, `kcompressd v0.5` (`vm.kcompressd` sysctl in `mm/page_io.c`), `CONFIG_LRU_GEN=y` (MGLRU compiled in), `CONFIG_PSI=y`, `CONFIG_BALANCE_ANON_FILE_RECLAIM=y`
- **Filesystems & Binder:** Android 13–17 compatibility fixes across `binder.c`, `ext4`, `f2fs`, `erofs`, and `fuse`, plus `CONFIG_BLK_INLINE_ENCRYPTION=y`
- **Networking & BPF:** `CONFIG_BPF_SYSCALL=y`, `CONFIG_BPF_JIT_ALWAYS_ON=y`, `CONFIG_CGROUP_BPF=y` with arm64 BPF JIT/hashtab crash fixes (`c0c133d6fd16`), `NET_SCH_FQ_CODEL=y`, `tcp_bic.ko` & `tcp_htcp.ko` modules, and security fixes for USB net/Bluetooth L2CAP/HID

#### 5. Display, Power, Haptics, NFC & Audio
- **WLED5 Anti-Flicker DC Dimming + CABC Lock:** Hardware-calibrated PM6150L WLED5 backlight current floor + 10-bit SDE DSPP PCC optical brightness compensation (composed cleanly with KCAL & Night Light) via `/sys/devices/platform/anti_flicker/{mode,dc,threshold,status}`
- **KCAL Display Calibration (`CONFIG_DRM_MSM_KCAL_CTRL=y`):** Full RGB/Hue/Saturation/Value/Contrast controls (`/sys/devices/platform/kcal_ctrl.0/`) with clean neutral PA HSIC reset on disable
- **Hardware Bypass Charging (`BYPASS_VOTER`):** True USBIN-to-VPH_PWR power bypass isolated from `USER_VOTER` and thermal/JEITA voters (`smb5-lib.c` / `qpnp-smb5.c`), supporting `POWER_SUPPLY_PROP_BATTERY_CHARGING_ENABLED` / `CHARGING_ENABLED` and writable `constant_charge_current_max`
- **Hardware Stability & Log Hygiene:** `aw8624` haptic reset-settle recovery fix, `SNxxx` NFC HAL read control & GPIO status (`drivers/nfc/nq-nci.c`), and `pr_debug` log cleanup across `ds28e16`, `qg-soc`, `qpnp-qg`, `smb5`, and `q6afe` ADSP

---

### Downloads & Flashing
1. **Kernel Flashable Zip (`Obsidian-AI-KazeSU-miatoll-*.zip`):** [FinalEditing/kernel_xiaomi_sm6250 Releases](https://github.com/FinalEditing/kernel_xiaomi_sm6250/releases)
2. **Paired KazeSU Manager APK (`com.kazesu.manager`, signed `0x33f`):** [FinalEditing/KazeSU Releases](https://github.com/FinalEditing/KazeSU/releases)
3. **Obsidian Studio App:** [AbdoAhmedElbanaa/ObsidianStudio](https://github.com/AbdoAhmedElbanaa/ObsidianStudio)

**Flashing Steps:**
- Flash the AnyKernel3 `.zip` in recovery (TWRP / OrangeFox / PBRP).
- Install the matching **KazeSU Manager** release APK from `FinalEditing/KazeSU` (must match the pinned `0x33f` certificate to receive root status & manager access).
- Reboot and enjoy!

---

### Building from Source

```bash
git clone -b kazesu https://github.com/FinalEditing/kernel_xiaomi_sm6250.git
cd kernel_xiaomi_sm6250
chmod +x build.sh
./build.sh
```

`build.sh` clones the pinned `FinalEditing/KazeSU` revision (`KSU_REF` inside `build.sh`), builds with Clang + ThinLTO + Polly using `vendor/xiaomi/miatoll_defconfig` with `KSU_EXPECTED_SIZE=0x33f` and `KSU_EXPECTED_HASH=72896f9683e18a2077e085d9c57984ee3d869796fea73cdce4c20434aad49245`, and generates an AnyKernel3 zip. A portable 4.14 kernel-side patch is also maintained at [`scripts/kazesu-4.14.patch`](scripts/kazesu-4.14.patch).

---

<a name="العربية"></a>

## العربية

كيرنل **Obsidian** المبني على Linux `4.14.357` لأجهزة شاومي `miatoll` (معالج Snapdragon 720G) بتطوير **AbdoElbanaa**، مترجم بـ LLVM/Clang 20 مع ThinLTO + Polly، ومجهّز بمحرك **Obsidian AI Engine**، و**14 حاكم معالج (CPUFreq Governors)**، و**KazeSU** (`v1.0.2-35070-obsidian`)، و**SUSFS v2.4.0**، و**NoMount**، و**KPM أصلي لـ ARM64 4.14**، و**Hideapps SU (ABI v3)**، مع تحسينات العتاد والشاشة والشحن.

### الأجهزة المدعومة (`miatoll`)
مدعوم لأنظمة **أندرويد 11 إلى 17** (`supported.versions=11-17`):
- **Redmi Note 9 Pro** (`joyeuse`)
- **Redmi Note 9S** (`curtana`)
- **Redmi Note 9 Pro Max** (`excalibur`)
- **POCO M2 Pro** (`gram`)

### أبرز المميزات المدمجة

#### 1. محرك الذكاء الاصطناعي اللحظي (`Obsidian AI Engine`)
- مصنّف أحمال عصبي يعمل بالحسابات الصحيحة الثابتة (`Q10 Fixed-Point`) داخل الكيرنل عبر `/sys/kernel/obsidian_ai/`.
- يراقب حمل المجدول `PELT/RT`، ترددات `LITTLE/BIG`، حمل معالج الرسوميات Adreno 618 من `kgsl_pwrctrl.c`، معدل اللمس، ضغط الذاكرة `PSI`، ومعدل تغير حرارة الهيكل `dT/dt` مع فصل حساسات الهيكل عن حساسات الشريحة، ويتوقف تلقائياً عند إطفاء الشاشة لتوفير البطارية.
- متوافق مباشرة مع تطبيق **[Obsidian Studio](https://github.com/AbdoAhmedElbanaa/ObsidianStudio)** للمراقبة اللحظية، البروفايلات، والتحكم الكامل بالعتاد والذكاء الاصطناعي.

#### 2. المجدول و14 حاكم معالج مدمج (`CPUFreq Governors`)
- الافتراضي عند الإقلاع هو `schedutil` مع دعم ضبط مستقل لكل عنقود (`policy0` لأنوية LITTLE و`policy6` لأنوية BIG)، وتفعيل `SCHED_CASS` و`EAS` و`UCLAMP` و`MSM_PERFORMANCE`.
- **5 حكام مخصصون يعتمدون على المجدول:** `gaming` (للألعاب وتقليل التقطيع)، `devkit` (للبرمجة والـ build المستمر)، `schedhorizon` (توازن يومي)، `pixutil` (سلاسة واجهة بأسلوب Pixel)، `schedsave` (توفير بطارية عميق مع أمان ضد التهنيج).
- **حاكما DBS Polling مخصصان:** `elementalx` و`alucard`.
- **الحكام القياسيون المفعّلون:** `schedutil`، `interactive`، `ondemand`، `conservative`، `performance`، `powersave`، `userspace`.

#### 3. الروت، الوحدات، العزل، وإخفاء الحالة (`KazeSU + SUSFS + NoMount + Hideapps SU`)
- **KazeSU (`v1.0.2-35070-obsidian`, UAPI 7):** وضع Manual Hook بدون الاعتماد على `KPROBES`، مع دعم **KPM Native ARM64 لـ 4.14** وإخفاء رموزه من `kallsyms`.
- **تطبيق المدير المتطابق والموقّع:**
  - الحزمة: `com.kazesu.manager`
  - حجم التوقيع: `0x33f` | بصمة SHA-256: `72896f9683e18a2077e085d9c57984ee3d869796fea73cdce4c20434aad49245`
- **SUSFS v2.4.0** بجميع خياراته الـ 11 مفعّلة بالكامل في الكيرنل.
- **NoMount (`v22`)** مدمج في الكيرنل مع تجاوز مباشر (`Direct Bypass`) لـ UIDs المضافة في Hideapps SU.
- **Hideapps SU (ABI v3):**
  - 12 طبقة عزل مع بروفايلات جاهزة (`BANKING`, `GAMING`, `LIGHT`, `CUSTOM`) ومرافق إخفاء (`Companion Cloak`) ومسارات مخصصة (`Custom Paths`) وكاشف ذكي (`Smart Detector`).
  - حماية أسماء الملفات والمسارات على مستوى `VFS / FUSE` (`fs/namei.c`, `fs/readdir.c`) لإخفاء مجلدات `Android/{data,obb,media}/<pkg>` والمسارات الحساسة مثل `/sdcard/MT2` عن التطبيقات المعزولة.
  - توحيد هوية الكيرنل `5.15.207-Obsidian` بين `uname()` و`/proc/version` وتنظيف `version`، وإخفاء `TracerPid` لعمليات المراقبة المعزولة، ومزامنة `selinux_kernel_status_page` (`sequence=2`, `policyload=1`) مع رفض سياقات KSU لثبات فحص SELinux.

#### 4. الذاكرة، الملفات، الشبكة، والعتاد
- **الذاكرة:** `ZRAM` (`lz4` + `ZRAM_ENTROPY`) مع تحسين قفل الـ slot، محرك ضغط خلفي `kcompressd v0.5`، دعم `MGLRU` و`PSI`، وإصلاحات استقرار `BPF JIT/hashtab` وتوافق `Binder` و`F2FS`/`EXT4`/`EROFS`/`FUSE` لأندرويد 13–17.
- **الشاشة:** تعتيم **WLED5 Anti-Flicker DC Dimming + CABC Lock** عبر `/sys/devices/platform/anti_flicker/` مع تعويض بصري عبر SDE DSPP PCC يعمل بتناغم مع **KCAL** (`/sys/devices/platform/kcal_ctrl.0/`) والوضع الليلي.
- **الشحن والعتاد:** شحن مباشر (**Hardware Bypass Charging**) عبر `BYPASS_VOTER` لتغذية الهاتف مباشرة من الشاحن وتقليل حرارة البطارية أثناء اللعب، مع تحسينات الاهتزاز (`aw8624`)، الـ NFC (`SNxxx`)، والصوت وتقليل رسائل السجل غير الضرورية في `dmesg`.

### طريقة التثبيت والاستخدام
1. حمّل ملف الفلاشر `Obsidian-AI-KazeSU-miatoll-*.zip` من [صفحة إصدارات الكيرنل](https://github.com/FinalEditing/kernel_xiaomi_sm6250/releases).
2. حمّل تطبيق **KazeSU Manager** الموقّع من [صفحة إصدارات KazeSU](https://github.com/FinalEditing/KazeSU/releases) (يجب استخدام النسخة الموقّعة بمفتاح Obsidian `0x33f` ليعمل الروت والتواصل مع الكيرنل).
3. فلّش ملف الكيرنل من الريكفري (TWRP / OrangeFox) ثم أعد التشغيل وثبّت تطبيق المدير (ويمكنك اختيارياً تثبيت [Obsidian Studio](https://github.com/AbdoAhmedElbanaa/ObsidianStudio)).

---

### Credits
- Linux `4.14` CAF / Xiaomi `sm6250` contributors
- [KazeSU](https://github.com/FinalEditing/KazeSU) & [KernelSU](https://github.com/tiann/KernelSU)
- [SUSFS for KernelSU](https://gitlab.com/simonpunk/susfs4ksu) & [NoMount](https://github.com/maxsteeel/nomount)
- [osm0sis AnyKernel3](https://github.com/osm0sis/AnyKernel3)
