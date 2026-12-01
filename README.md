# Obsidian Kernel — Xiaomi `miatoll` (`SM6250` / QTI `atoll`)

**Author / Maintainer:** [AbdoElbanaa](https://github.com/AbdoAhmedElbanaa)
**Repository:** [FinalEditing/kernel_xiaomi_sm6250](https://github.com/FinalEditing/kernel_xiaomi_sm6250) (`kazesu` branch)
**Companion Manager:** [FinalEditing/KazeSU](https://github.com/FinalEditing/KazeSU) (`com.kazesu.manager`)

> **[English Documentation](#english-documentation)** · **[التوثيق الكامل بالعربية](#التوثيق-الكامل-بالعربية)**

---

## English Documentation

### 1. Device & Android Compatibility

| Item | Details |
| :--- | :--- |
| **Platform / SoC** | Qualcomm SM6250 / QTI `atoll` (`CONFIG_ARCH_ATOLL=y`, `CONFIG_ARCH_SDMMAGPIE=y`) |
| **Supported Devices (`miatoll`)** | Redmi Note 9 Pro (`joyeuse`) · Redmi Note 9S (`curtana`) · Redmi Note 9 Pro Max (`excalibur`) · POCO M2 Pro (`gram`) |
| **Android Versions** | Android 11 – Android 17 (`AnyKernel3` `supported.versions=11-17`; KazeSU Manager `minSdk 24` / `targetSdk 37`) |
| **Kernel Base** | Linux `4.14.357` (`CONFIG_LOCALVERSION="-Obsidian-v1"`) |
| **Reported Kernel Identity** | Uniform `5.15.207-Obsidian` via `CONFIG_FAKE_UNAME_5_15=y` (synchronized across `uname()`, `/proc/version`, and runtime `os.version`) |
| **Compiler & Linker** | LLVM 20 Clang (`clang-r547379` / Neutron Clang), `LLVM=1`, `LLVM_IAS=1`, ThinLTO (`CONFIG_THINLTO=y`), `CONFIG_LLVM_POLLY=y` |

---

### 2. Core Features & Subsystems

#### A. Toolchain Optimization & Kernel Hardening
- **Clang ThinLTO + Polly + Performance Optimization:** `CONFIG_LTO_CLANG=y`, `CONFIG_THINLTO=y`, `CONFIG_LLVM_POLLY=y`, `CONFIG_CC_OPTIMIZE_FOR_PERFORMANCE=y`, `CONFIG_INLINE_OPTIMIZATION=y`, `CONFIG_LD_DEAD_CODE_DATA_ELIMINATION=y`, `CONFIG_TOOLS_SUPPORT_RELR=y`, `CONFIG_JUMP_LABEL=y`.
- **Memory & Control-Flow Hardening:** `CONFIG_SHADOW_CALL_STACK=y`, `CONFIG_CC_STACKPROTECTOR_STRONG=y`, `CONFIG_SLAB_FREELIST_RANDOM=y`, `CONFIG_SLAB_FREELIST_HARDENED=y`, `CONFIG_ARM64_SW_TTBR0_PAN=y`, `CONFIG_ARM64_SSBD=y`, `CONFIG_SECCOMP=y`, `CONFIG_SECCOMP_FILTER=y`.

#### B. Obsidian AI Engine, Scheduler & CPUFreq Governors
- **Obsidian AI Engine (`CONFIG_OBSIDIAN_AI_ENGINE=y`):** Real-time in-kernel workload classifier (`kernel/sched/obsidian_ai.c`) exposing live sysfs controls and telemetry under `/sys/kernel/obsidian_ai/`:
  - Read/Write: `enabled`, `mode`, `sample_interval_ms`, `hysteresis_ms`, `override_class`, `weights`
  - Read-Only: `features`, `state`, `stats`
  - **Calibrated Thermal Probing:** Distinguishes skin/chassis thermal sensors (`quiet-therm-usr`, `sdm-skin-therm-usr`, `chg-skin-therm-usr`) from CPU/GPU die sensors (`cpu-1-0-usr`, `gpuss-0-usr`) so normal die temperatures do not trigger false thermal guards when the chassis is cool.
- **14 Built-in CPUFreq Governors (`schedutil` default on boot):**
  - **Scheduler-Driven:** `schedutil`, `gaming`, `devkit`, `schedhorizon`, `pixutil`, `schedsave`
  - **Classic / Polling:** `performance`, `powersave`, `userspace`, `ondemand`, `conservative`, `interactive`, `elementalx`, `alucard`
- **Scheduling & Power Architecture:** `CONFIG_SCHED_CASS=y`, `CONFIG_SCHED_TUNE=y`, `CONFIG_UCLAMP_TASK=y`, `CONFIG_UCLAMP_TASK_GROUP=y`, `CONFIG_DEFAULT_USE_ENERGY_AWARE=y`, `CONFIG_PELT_UTIL_HALFLIFE_16=y`, `CONFIG_WQ_POWER_EFFICIENT_DEFAULT=y`, `CONFIG_CPUSET_ASSIST=y` (`AUDIO_APP`, `BG`, `CAMERA`, `FG`, `RESTRICTED`, `SYSTEM_BG`), `CONFIG_MSM_PERFORMANCE=y` (with `CPU_BOOST` & `SCHED_WALT` kept disabled for thermal balance).

#### C. Memory, Compression, I/O & Filesystems
- **ZRAM + LZ4 + Entropy:** `CONFIG_ZRAM=y` (`lz4` default, `CONFIG_CRYPTO_LZ4KD=y`, `CONFIG_ZRAM_ENTROPY=y`, `CONFIG_ZRAM_ENTROPY_THRESHOLD=100000`), ZRAM atomic slot-unlock RMW optimization, and LZ4 HC bounds fix.
- **`kcompressd v0.5`:** Asynchronous background swap-page compression worker (`mm/page_io.c`, `/proc/sys/vm/kcompressd`).
- **Reclaim & Virtual Memory:** `CONFIG_LRU_GEN=y` (MGLRU compiled in for opt-in enablement), `CONFIG_PSI=y`, `CONFIG_BALANCE_ANON_FILE_RECLAIM=y`, `CONFIG_OPLUS_MM_HACKS=y`, bounded reclaim behavior, and backported stability fixes across `EXT4`, `F2FS`, `EROFS`, `FUSE`, and Android `Binder`.
- **Storage & Encryption:** `CONFIG_CFQ_GROUP_IOSCHED=y`, `CONFIG_BLK_INLINE_ENCRYPTION=y`, `CONFIG_BLK_INLINE_ENCRYPTION_FALLBACK=y`.

#### D. Display, Power, Audio & Device Hardware
- **WLED5 Anti-Flicker DC Dimming & CABC Lock:** Hardware-calibrated DC dimming via `/sys/devices/platform/anti_flicker` (`mode`, `dc`, `threshold`, `status`), locking `qcom-spmi-wled` CABC modulation off in Low Light mode while smoothly compensating luminance in 10-bit SDE DSPP PCC alongside KCAL and DisplayTransform matrices.
- **KCAL Color Calibration (`CONFIG_DRM_MSM_KCAL_CTRL=y`):** Full SDE DSPP color tuning with clean neutral PA HSIC register reset on disable.
- **Hardware Bypass Charging (`BYPASS_VOTER`):** Isolates bypass voting (`CHG_DISABLE`, `CP_DISABLE`, `PL_DISABLE`) in `drivers/power/supply/qcom/smb5-lib.c` while keeping `USBIN -> VPH_PWR` active, emitting immediate `power_supply_changed()` uevents and exposing writeable `constant_charge_current_max`.
- **Hardware & Dmesg Polish:**
  - `aw8624` haptics (`CONFIG_AW8624_HAPTIC=y`) reset settle and transient probe recovery hardening.
  - `NFC_NQ` (`CONFIG_NFC_NQ=y`) with SNxxx HAL read control and GPIO status reporting.
  - Quieted benign telemetry/probe log noise across `ds28e16`, `smb5-lib`, `qg-soc`, `qpnp-qg`, and `techpack/audio` (`q6afe` `ADSP_EBADPARAM`).

#### E. Networking, BPF & Security Backports
- **eBPF Stability:** `CONFIG_BPF_SYSCALL=y`, `CONFIG_BPF_JIT_ALWAYS_ON=y`, `CONFIG_BPF_JIT_DEFAULT_ON=y`, `CONFIG_CGROUP_BPF=y` with BPF JIT & hashtab crash fixes.
- **Networking Stack:** `cubic` default TCP congestion control (`tcp_bic.ko` and `tcp_htcp.ko` loadable modules built), `CONFIG_NET_SCH_FQ_CODEL=y`, `CONFIG_NET_SCH_HTB=y`, `CONFIG_NF_TABLES=y`, `NF_NAT` IPv4/IPv6 masquerading.
- **CIP Security Backports:** Validated USB endpoint descriptors (`kaweth`, `kalmia`, `pegasus`, `cdc-phonet`), HID report bounds (`wacom`), and Bluetooth L2CAP/MGMT payload validation.

#### F. KazeSU Root, Kernel Modules & Privacy Isolation Stack
- **KazeSU (`CONFIG_KSU=y`, Manual Hook + Stealth):**
  - Uses explicit manual hooks (`CONFIG_KSU_MANUAL_HOOK=y`, `CONFIG_KSU_MANUAL_SU=y`, `CONFIG_KSU_STEALTH=y`, UAPI 7) with KPROBES disabled.
  - Strictly pinned to `com.kazesu.manager` signed with Obsidian Manager key (`KSU_EXPECTED_SIZE=0x33f`, cert SHA-256: `72896f9683e18a2077e085d9c57984ee3d869796fea73cdce4c20434aad49245`).
- **SUSFS v2.4.0 Addon:** All 11 `CONFIG_KSU_SUSFS_*` options enabled (`SUS_PATH`, `SUS_MOUNT`, `SUS_KSTAT`, `SPOOF_UNAME`, `ENABLE_LOG`, `HIDE_KSU_SUSFS_SYMBOLS`, `SPOOF_CMDLINE_OR_BOOTCONFIG`, `OPEN_REDIRECT`, `SUS_MAP`, `PRIORITY_UID_FILTER`).
- **NoMount VFS Redirection (`CONFIG_NOMOUNT=y` + `CONFIG_KEYS=y`):** Built-in kernel VFS path redirection backend.
- **Native 4.14 ARM64 KPM (`CONFIG_KPM=y`):** Native 4.14 kernel module loader with KPM symbol hiding in `kallsyms`.
- **Hideapps SU (ABI v3) & Runtime Consistency Hardening:**
  - 12 per-app / profile isolation layers, custom path hiding rules, Companion Cloak, NoMount direct bypass, Smart Detector, and live kernel audit in KazeSU Manager.
  - VFS + FUSE/SDCardFS `lookup` & `readdir` name isolation (`fs/namei.c`, `fs/readdir.c`, `hideapps.c`) covering `Android/{data,obb,media}/<pkg>` and external storage custom paths (`/sdcard/...`, `/storage/emulated/...`, `/mnt/user/...`).
  - SELinux stock-state surface masking with synchronized policy status counters (`status.sequence` / `status.policyload` aligned with `avd.seqno`).
  - `TracerPid` masking (`fs/proc/array.c`) for isolated targets, clean `uname` / `/proc/version` identity parity, and resetprop hardening in `ksud`.

---

### 3. Flashing & Paired Manager

1. Download the latest `Obsidian-AI-KazeSU-miatoll-*.zip` from [**Kernel Releases**](https://github.com/FinalEditing/kernel_xiaomi_sm6250/releases/latest).
2. Download and install the matching **Obsidian KazeSU Manager** (`KazeSU_*_arm64-v8a-release.apk` or `universal-release.apk`) from [**KazeSU Releases**](https://github.com/FinalEditing/KazeSU/releases/latest).
   - **Important:** Only APKs signed with the Obsidian Manager certificate (`0x33f`, SHA-256 `72896f9683e18a2077e085d9c57984ee3d869796fea73cdce4c20434aad49245`) are authorized by this kernel build.
3. Flash the AnyKernel3 zip in a `miatoll`-compatible recovery (AnyKernel3 automatically backs up `boot` and `dtbo` to `/sdcard/backup_boot.img` and `/sdcard/backup_dtbo.img` before patching).

---

### 4. Building from Source

```bash
git clone https://github.com/FinalEditing/kernel_xiaomi_sm6250.git -b kazesu
cd kernel_xiaomi_sm6250
./build.sh
```

- Portable Linux 4.14 kernel patch for KazeSU + KPM + SUSFS + Hideapps SU + SELinux hide is tracked in [`scripts/kazesu-4.14.patch`](scripts/kazesu-4.14.patch).
- Automated builds run via [`.github/workflows/build-kernel.yml`](.github/workflows/build-kernel.yml).

---

## التوثيق الكامل بالعربية

### ١. التوافق والأجهزة المدعومة

| البند | التفاصيل |
| :--- | :--- |
| **المعالج / المنصة** | Qualcomm SM6250 / QTI `atoll` (`CONFIG_ARCH_ATOLL=y`, `CONFIG_ARCH_SDMMAGPIE=y`) |
| **الأجهزة المدعومة (`miatoll`)** | Redmi Note 9 Pro (`joyeuse`) · Redmi Note 9S (`curtana`) · Redmi Note 9 Pro Max (`excalibur`) · POCO M2 Pro (`gram`) |
| **إصدارات أندرويد** | أندرويد 11 إلى 17 (`supported.versions=11-17` في `AnyKernel3`؛ وتطبيق KazeSU Manager يدعم `minSdk 24` حتى `targetSdk 37`) |
| **نواة الأساس** | Linux `4.14.357` (`CONFIG_LOCALVERSION="-Obsidian-v1"`) |
| **هوية النواة الموحدة** | `5.15.207-Obsidian` عبر `CONFIG_FAKE_UNAME_5_15=y` (متطابقة تمامًا بين `uname()` و`/proc/version` وخصائص النظام `os.version`) |
| **سلسلة البناء والتحسين** | LLVM 20 Clang (`clang-r547379` / Neutron Clang) مع `ThinLTO` و`LLVM Polly` وتجريد الكود الميت وتقنية `RELR` |

---

### ٢. المميزات الكاملة للنواة

#### أ. التحسينات الأمنية والمعمارية (Compiler & Security Hardening)
- مترجمة بـ **Clang ThinLTO + LLVM Polly + `-O3`/Performance** مع `CONFIG_LD_DEAD_CODE_DATA_ELIMINATION=y` و`CONFIG_JUMP_LABEL=y`.
- تفعيل طبقات الحماية: `Shadow Call Stack`، `CONFIG_CC_STACKPROTECTOR_STRONG=y`، عشوائية وتقوية قوائم `SLAB`، `SW_TTBR0_PAN`، `ARM64_SSBD`، ودعم `SECCOMP` الكامل.

#### ب. محرك الذكاء Obsidian AI والجدولة ومحافظ المعالج
- **محرك الذكاء داخل النواة (`CONFIG_OBSIDIAN_AI_ENGINE=y`):** يصنف أحمال التشغيل لحظيًا عبر المسار `/sys/kernel/obsidian_ai/`:
  - عقد قابلة للتعديل: `enabled`، `mode`، `sample_interval_ms`، `hysteresis_ms`، `override_class`، `weights`
  - عقد قراءة ومتابعة: `features`، `state`، `stats`
  - **معايرة مجسات الحرارة:** فصل مجسات حرارة الهيكل/البطارية (`quiet-therm-usr`, `sdm-skin-therm-usr`, `chg-skin-therm-usr`) عن مجسات المعالج والرسوميات (`cpu-1-0-usr`, `gpuss-0-usr`) لمنع الخنق الحراري الوهمي أثناء برودة الجهاز.
- **١٤ حاكم تردد معالج مدمج (`schedutil` هو الافتراضي عند الإقلاع):**
  - **حكام الجدولة:** `schedutil`، `gaming`، `devkit`، `schedhorizon`، `pixutil`، `schedsave`
  - **الحكام التقليدية والاستطلاعية:** `performance`، `powersave`، `userspace`، `ondemand`، `conservative`، `interactive`، `elementalx`، `alucard`
- **الجدولة وإدارة الطاقة:** `CONFIG_SCHED_CASS=y`، `CONFIG_SCHED_TUNE=y`، `UCLAMP`، `Energy Aware`، `CPUSET_ASSIST` لتوزيع المهام على الأنوية (`FG`, `BG`, `CAMERA`, `AUDIO_APP`, `SYSTEM_BG`, `RESTRICTED`)، والإبقاء على `CONFIG_MSM_PERFORMANCE=y` كمنظم حراري مع إبقاء `CPU_BOOST` و`SCHED_WALT` معطلين لتقليل الحرارة واستنزاف البطارية.

#### ج. الذاكرة والضغط والتخزين وأنظمة الملفات
- **ZRAM بضغط LZ4 + Entropy:** مع تحسين قفل الـ slot دون عمليات قراءة/تعديل/كتابة ذرية مكلفة، وإصلاح حدود `LZ4 HC`.
- **`kcompressd v0.5`:** خيط ضغط خلفي غير متزامن لصفحات الـ swap (`/proc/sys/vm/kcompressd`).
- **إدارة الذاكرة:** تضمين `MGLRU` (`CONFIG_LRU_GEN=y` للتفعيل الاختياري)، `PSI`، موازنة استعادة الذاكرة `BALANCE_ANON_FILE_RECLAIM`، تحسينات `OPLUS_MM_HACKS`، وتحديثات واستقرار لأنظمة `EXT4` و`F2FS` و`EROFS` و`FUSE` و`Binder` و`CFQ Group I/O` والتشفير المضمن `Inline Encryption`.

#### د. الشاشة والشحن والصوت والعتاد
- **تعتيم DC المضاد للوميض وقفل CABC (`WLED5 Anti-Flicker`):** تحكم عبر `/sys/devices/platform/anti_flicker` (`mode`, `dc`, `threshold`, `status`) لمنع وميض الإضاءة المنخفضة وتعويض السطوع عبر مصفوفة `DSPP PCC` بدقة 10-bit بالتكامل مع `KCAL` والإضاءة الليلية.
- **معايرة الألوان `KCAL` (`CONFIG_DRM_MSM_KCAL_CTRL=y`):** مع تنظيف مسجلات `PA HSIC` تلقائيًا عند التعطيل.
- **الشحن المباشر عتاديًا (`Hardware Bypass Charging`):** عبر `BYPASS_VOTER` في `smb5-lib.c` لإيقاف شحن البطارية وتمرير الطاقة مباشرةً من الشاحن للنظام (`USBIN -> VPH_PWR`) مع إتاحة تعديل `constant_charge_current_max`.
- **تحسينات العتاد وتقليل ضجيج السجلات:** دعم `aw8624` للاهتزاز مع استقرار إعادة الضبط، ودعم `NFC_NQ` / `SNxxx HAL & GPIO`، وتقليل رسائل التشخيص المتكررة غير الضارة في `ds28e16` و`qg-soc` و`qpnp-qg` و`q6afe`.

#### هـ. الشبكة وBPF والتحديثات الأمنية
- دعم `eBPF` و`BPF JIT` مع إصلاحات استقرار الـ `hashtab`، وتحكم `fq_codel` و`HTB` و`Netfilter/nftables`، ووحدتي `tcp_bic.ko` و`tcp_htcp.ko` بجانب `cubic` الافتراضي، وتحديثات أمنية من `CIP` لـ `USB` و`HID` و`Bluetooth`.

#### و. منظومة الروت KazeSU والعزل والخصوصية
- **KazeSU (`CONFIG_KSU_MANUAL_HOOK=y` + `STEALTH` + UAPI 7):** يعتمد خطافات يدوية صريحة دون `KPROBES`، ومرتبط حصريًا بتوقيع تطبيق `KazeSU Manager` (`com.kazesu.manager`, حجم الشهادة `0x33f`, بصمة SHA-256: `72896f9683e18a2077e085d9c57984ee3d869796fea73cdce4c20434aad49245`).
- **إضافة `SUSFS v2.4.0`:** تفعيل جميع خيارات SUSFS الإحدى عشر في النواة.
- **`NoMount` (`CONFIG_NOMOUNT=y`):** إعادة توجيه مسارات VFS مدمجة داخل النواة.
- **`Native 4.14 ARM64 KPM` (`CONFIG_KPM=y`):** دعم وحدات النواة مع إخفاء رموزها من `kallsyms`.
- **منظومة `Hideapps SU` (ABI v3) وتقوية العزل:**
  - ١٢ طبقة عزل لكل تطبيق وملفات تعريف جاهزة (`Banking` / `Gaming` / `Light` / `Custom`)، مسارات مخصصة، `Companion Cloak`، ربط مباشر مع `NoMount`، والكاشف الذكي والفحص المباشر داخل المدير.
  - عزل أسماء المجلدات والمسارات عبر `VFS` و`FUSE/SDCardFS` (`Android/{data,obb,media}/<pkg>` ومسارات الذاكرة الخارجية مثل `/sdcard/MT2`).
  - إخفاء حالة `SELinux` المعدّلة ومزامنة عدادات سياسة SELinux (`sequence` و`policyload` مع `avd.seqno`).
  - إخفاء `TracerPid` في `/proc/<pid>/status` للتطبيقات المعزولة، وتوحيد `uname`/`/proc/version`، وتحسين `resetprop` في `ksud`.

---

### ٣. التثبيت والتوافق مع المدير

1. نزّل أحدث نسخة نواة `Obsidian-AI-KazeSU-miatoll-*.zip` من [**صفحة إصدارات النواة**](https://github.com/FinalEditing/kernel_xiaomi_sm6250/releases/latest).
2. نزّل وثبّت **تطبيق KazeSU Manager المتوافق** (`KazeSU_*_arm64-v8a-release.apk` أو `universal-release.apk`) من [**صفحة إصدارات KazeSU**](https://github.com/FinalEditing/KazeSU/releases/latest).
   - **تنبيه مهم:** لن تمنح النواة صلاحيات المدير إلا للنسخة الموقّعة بشهادة Obsidian المعتمدة (`0x33f` / `72896f9683e18a2077e085d9c57984ee3d869796fea73cdce4c20434aad49245`).
3. ثبّت ملف الـ zip من خلال ريكفري مخصص لأجهزة `miatoll` (يقوم `AnyKernel3` تلقائيًا بأخذ نسخة احتياطية من `boot` و`dtbo` في `/sdcard/` قبل التفليش).

---

### ٤. البناء من المصدر

```bash
git clone https://github.com/FinalEditing/kernel_xiaomi_sm6250.git -b kazesu
cd kernel_xiaomi_sm6250
./build.sh
```

- تتوفر رقعة Linux 4.14 المجمعة لجميع ميزات KazeSU وKPM وSUSFS وHideapps SU وSELinux في [`scripts/kazesu-4.14.patch`](scripts/kazesu-4.14.patch).
