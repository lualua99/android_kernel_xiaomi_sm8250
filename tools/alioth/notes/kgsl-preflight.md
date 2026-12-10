# kgsl 上机判读手册（alioth / SM8250 / 4.19→6.1）

拿到本轮 minidump 后照着查，不用再推理。**每一行结论都标了 `实测`（我验证过，附判据）或 `推测`（推理，未验证）。**

本轮内核侧新增的观测（`98bdf424b` 之后的工作区改动，横向队友在写）：

| trace 行（实测格式，来自 `drivers/soc/qcom/alioth_bootlog.c:2813-2849`） |
|---|
| `alioth: kgsl probe <stage> ret=<long>` |
| `alioth: kgsl open pid=%d tgid=%d comm=%s ret=%d` |
| `alioth: kgsl close pid=%d tgid=%d comm=%s ret=%d` |
| `alioth: kgsl ioctl nr=%u ret=%ld pid=%d comm=%s` |

> **判读第一件事：输出是有预算的（实测）**。`alioth_bootlog.c:2728-2729` 定义 `ALIOTH_KGSL_TRACE_MAX 96`、`ALIOTH_KGSL_FAIL_MAX 8`；`alioth_kgsl_want_trace()` 的规则是「前 96 行全打，之后只打失败，失败最多再 8 行」。设置 `alioth.opt` bit2（`ALIOTH_OPT_KGSL_VERBOSE`）后变成「所有失败 + 每 16 个成功里打 1 个」。
> **所以：后面某个 ioctl 没出现在 dump 里，不等于它没被调用。** 需要全序列时用 `opt=0004` 重打一轮。

---

## 1. 二进制普查

### 1.1 拿到了（实测）

本机没有解包好的 vendor 目录，`/mnt/d/tmp`、`~/alioth-work` 里也没有 `libgsl.so`。但我从本机已有的**原厂整包**里直接抽出来了，没碰设备：

```
/mnt/d/AppStoreDownload/alioth_images_OS1.0.6.0.TKHCNXM_13.0/images/super.img
```

| 项 | 值 |
|---|---|
| 来源 ROM | `alioth_images_OS1.0.6.0.TKHCNXM_13.0`（HyperOS 1.0.6.0，Android 13） |
| super.img | 7,854,040,524 字节，**Android sparse 格式**（magic `0xED26FF3A`），展开 8.50 GiB |
| 抽出路径 | LP 分区 `vendor_a`（1 extent，3,399,320 扇区 @ 12,267,520）→ ext4 → `/lib64/libgsl.so` |
| libgsl.so | inode **3280**，**2,129,992 字节**，`ELF 64-bit LSB shared object, ARM aarch64, for Android 30, stripped`，BuildID `db9ac15e4b838082c2264ac397d1cdbf` |
| 同目录 | `libEGL_adreno.so`（→ `egl/libEGL_adreno.so` 符号链接）、`libGLESv2_adreno.so`、`libadreno_utils.so`、`libq3dtools_adreno.so` |

**抽法（实测，可复现）**：本机没有 `lpunpack` / `simg2img` / `7z`，只有 `debugfs`。所以用纯 Python 分三层读：sparse chunk 表 → LP 元数据（geometry `magic 0x616c4467` 在展开偏移 4096；元数据头 `magic 0x414C5030` 在 12288，v10.2，`header_size=256`，4 个表描述符在头内偏移 80，**两个 checksum 是 32 字节 SHA256，不是 4 字节**，按 4 字节解会得到垃圾偏移）→ vendor ext4 超级块 + inode/extent 树。
脚本落在 `/tmp/{sparse,ext4}.py`（临时文件，不随仓库走）。`super.img` 里 `system_a/product_a/vendor_a/system_ext_a/odm_a/mi_ext_a` 各 1 个 extent，`_b` 侧全空。

> 说明：这份是 HyperOS 1.0.6.0 的 vendor，设备上跑的可能是别的版本。**ABI 层面 libgsl 一直是 kgsl 字符设备那套**，但具体版本差异我没法从本机排除（见 4.1）。

### 1.2 最有价值的 5 条指纹（全部 `strings -a` 实测）

1. `/dev/kgsl-3d0` —— 主设备节点，**GL 真正的入口**
2. `/dev/kgsl-2d0`、`/dev/kgsl-2d1` —— 2D 引擎节点（本树没搬对应驱动，见 3.4）
3. `/sys/class/kgsl/kgsl-3d0/snapshot` —— 崩溃时 libgsl 自己会去读 snapshot
4. `/sys/kernel/debug/kgsl/proc/%d/mem` —— per-process 内存调试节点（`debugfs` 未挂时它是死路径，不致命）
5. `/dev/ion` + 字符串 `Failed to allocate ION memory %d. Try to raise FD limit with ulimit -n 2048` —— **libgsl 前置依赖 ION**，与本树 `drivers/misc/alioth_ion.c` 直接相关

补充两条同样实测的：
- **`libgsl.so` 里 `/dev/dri`、`renderD`、`drm` 一个都没有**（`strings -a libgsl.so | grep -iE "renderD|/dev/dri|drm"` 输出为空）→ **AGENTS 4.6「厂商 GL 从不打开 renderD128」得到二进制级证实**。
- **`libEGL_adreno.so` 与 `libGLESv2_adreno.so` 的 `DT_NEEDED` 里都有 `libgsl.so`**（解析 `.dynamic` 实测）→ AGENTS 4.6 那条也成立。

### 1.3 ioctl 普查：libgsl 到底发哪些命令号

方法（实测）：`libgsl.so` 的 `.text` 在文件偏移 `0xbb000`、大小 `0x149c54`。常量不是单个 32 位立即数，而是 `mov w1,#0x936` + `movk w1,#0xc048,lsl#16` 两拍，所以裸扫 4 字节扫不到（我第一次扫出 0 个）。改用 `~/toolchains/clang-14.0.6/bin/aarch64-linux-gnu-objdump -d` 反汇编后做 MOVZ/MOVK 常量传播。
> 坑：objdump 会打行尾注释 `// #2358`，正则不去掉注释就永远只拿到高 16 位（我第一次得到一堆 `0xc0180000`）。

libgsl 内部有一个公共派发器 `0x1eac98`（objdump 显示为 `ioctl_kgsl_cff_dump+0x70`），全库 88 处 `bl` 到它，它内部再 `bl ioctl@plt`。合并直接调用后共 **90 个调用点，解出 41 个不同命令号**。

命令号本身用**仓库里的 uapi 头**算，不是我背的：把 `include/uapi/linux/msm_kgsl.h` 拷出来，用本机 gcc 编一个打印 `_IOC_NR/_IOC_SIZE` 的小程序（x86_64 也是 LP64，`void*`/`size_t` 同宽，结构体大小与 aarch64 一致）。

**结论：41 个里 35 个由内核通用表 `kgsl_ioctl_funcs[]` 服务，3 个由 `adreno_ioctl_funcs[]` 兜底服务，6 个内核会回 `-ENOIOCTLCMD`。**

| libgsl 用的 nr | cmd | 内核认不认 |
|---|---|---|
| 0x02 | `0xc0180902` DEVICE_GETPROPERTY | 认（`kgsl_ioctl_funcs`） |
| 0x07 | `0x400c0907` DEVICE_WAITTIMESTAMP_CTXTID | 认 |
| 0x13 / 0x14 | `0xc0080913` / `0x40040914` DRAWCTXT_CREATE / DESTROY | 认 |
| 0x15 | `0xc0300915` MAP_USER_MEM | 认 |
| 0x16 / 0x17 | READTIMESTAMP_CTXTID / FREEMEMONTIMESTAMP_CTXTID | 认 |
| 0x21 / 0x24 | SHAREDMEM_FREE / FLUSH_CACHE | 认 |
| 0x2f | `0xc018092f` GPUMEM_ALLOC | 认 |
| 0x32 / 0x33 | SETPROPERTY / TIMESTAMP_EVENT | 认 |
| 0x34 / 0x35 / 0x36 / 0x37 | GPUMEM_ALLOC_ID / FREE_ID / GET_INFO / SYNC_CACHE | 认 |
| 0x40 / 0x41 / 0x42 / 0x43 | SYNCSOURCE_* | 认 |
| 0x45–0x4a | GPUOBJ_* / **GPU_COMMAND** | 认 |
| 0x4c | GPUOBJ_SET_INFO | 认 |
| 0x50 / 0x51 / 0x52 / 0x54 / 0x55 | SPARSE_* / GPU_SPARSE_COMMAND | 认 |
| 0x38 / 0x3a / 0x3b | PERFCOUNTER_GET / QUERY / READ | 认（**走 `adreno_ioctl` 兜底**） |
| **0x06** | `0x40080906` DEVICE_WAITTIMESTAMP | **不认 → -515** |
| **0x11** | `0xc0080911` CMDSTREAM_READTIMESTAMP | **不认 → -515** |
| **0x12** | `0x40100912` CMDSTREAM_FREEMEMONTIMESTAMP | **不认 → -515** |
| **0x25** | `0x40080925` DRAWCTXT_SET_BIN_BASE_OFFSET | **不认 → -515** |
| **0x31** | `0x40200931` CFF_USER_EVENT | **不认 → -515** |
| **0x44** | `0x40180944` CFF_SYNC_GPUOBJ | **不认 → -515** |

那 6 个不认的在 `kgsl_ioctl.c` 里就是被注释掉的老命令（`/* IOCTL_KGSL_DEVICE_WAITTIMESTAMP is no longer supported */` 等）。
**推测（未验证）**：这 6 个是 a3xx/a4xx 时代的 legacy 路径（CFF = command forwarding、bin base offset = binning），a650 正常渲染不该走；**如果 dump 里第一条失败的 ioctl 就是它们之一，说明用户态走了兼容分支**，要先确认它是不是致命（有的库探测失败后会退回新路径）。

### 1.4 顺带纠正「提交路径」

`IOCTL_KGSL_RINGBUFFER_ISSUEIBCMDS(0x10)` 和 `IOCTL_KGSL_SUBMIT_COMMANDS(0x3d)` 的名字在 `strings` 里有（那是错误提示串），但**反汇编里解不出 0x10 / 0x3d 的立即数**。原因实测：`ioctl_kgsl_cmdstream_issueibcmds`（`0x1ed738`）整个函数体就是 `bl 1ed1b0 <ioctl_kgsl_gpu_command>` —— **老名字是空壳，真正下发的是 0x4a `IOCTL_KGSL_GPU_COMMAND`**。
所以「期望序列」里不要等 `nr=16`（见 2.2）。

---

## 2. 判读表（核心）

### 2.1 先记三条硬规则（全部 `实测`）

1. **probe 的 stage 行只在失败时打，只有 `done` 在成功时打 `ret=0`**。看 `drivers/gpu/msm/kgsl.c:5386-5529` 与 `adreno.c:1570-1764` 的 `ALIOTH_KGSL_PROBE` 位置：除 `done` 外全部在 `if (status) { ... }` 分支里。
   → **健康的一轮，probe 应该只有一行：`alioth: kgsl probe done ret=0`**。
2. **`irq` 成功时返回的是正数 IRQ 号，不是 0**（`kgsl.c:5342-5355`：`return ret ? ret : num;`），但成功不打行；只有 `ret<0` 才打（`kgsl.c:5436-5441`）。所以**看到 `irq` 行就一定是失败**。
3. **`-ENOIOCTLCMD` 在 trace 里是 `-515`，不是 `-25`**。`include/linux/errno.h:17` `#define ENOIOCTLCMD 515`；`fs/ioctl.c:52-53` 才把它改写成 `-ENOTTY(-25)` 还给用户态。
   → **在 dump 里 grep `ret=-25` 找不到 ABI 不匹配，要 grep `ret=-515`。**

### 2.2 期望的正常序列

用户态（libgsl）这侧（**推测**，依据 1.3 的命令号普查 + 各 wrapper 语义，没有真机 logcat 对照）：

```
open /dev/kgsl-3d0            → alioth: kgsl open ... ret=0
ioctl nr=2  (0x02 GETPROPERTY)      ← 13 个调用点，启动期最密集，查 VERSION/CAPS/UBWC 等
ioctl nr=69 (0x45 GPUOBJ_ALLOC) / nr=33 (0x21 SHAREDMEM_FREE) / nr=54 (0x36 GPUMEM_GET_INFO)
ioctl nr=19 (0x13 DRAWCTXT_CREATE)
ioctl nr=74 (0x4a GPU_COMMAND) ← 真正的提交，不是 0x10 issueibcmds（见 1.4）
ioctl nr=64/66/67 (0x40/0x42/0x43 SYNCSOURCE_*)
close                          → alioth: kgsl close ... ret=0
```

> **`nr` 是十进制**：trace 用 `%u` 打（`alioth_bootlog.c:2839`），所以 dump 里是 `nr=74` 而不是 `nr=0x4a`。下表和 2.5 都给了十/十六进制两种写法。

内核这侧 probe 只应出现：

```
alioth: kgsl probe done ret=0
```
外加（band-out 的设计内输出，`dev_info`，`kgsl_iommu.c:2776-2777`）：
```
vendor SMMU register API unavailable, using nommu
```

**厂商 kgsl 与上游 adreno 的根本差别（实测）**：厂商栈是**字符设备 ABI**——`open/ioctl/close` 走 `/dev/kgsl-3d0`，命令号由 `include/uapi/linux/msm_kgsl.h` 定义、以 `_IOC_NR` 索引 `kgsl_ioctl_funcs[]`（`kgsl_device.h:26-28` 用 `[_IOC_NR(_cmd)] = {...}` 指定初始化）。上游 adreno 走 DRM，是 `renderD128` + `DRM_IOCTL_*`。两者没有兼容层，`/dev/dri/renderD128` 不存在是设计（AGENTS 6.1），不是缺件。

### 2.3 probe stage 判读表

> **证据等级说明**：stage 名、打印位置（哪一行代码触发）、以及「哪些返回码是常数」全部是 `实测`（直接读 `adreno.c` / `kgsl.c` 源码得到）。「典型 ret → 含义」里带框架语义推断的部分（如 `-517` = irqdomain 未就绪、`-110` = GMU 握手超时）是 `推测`，已在对应行注明。

行号均为当前工作区实测。`ret` 列给的是「常见值 → 含义」。

| stage | 典型 ret | 含义 | 下一步动作 |
|---|---|---|---|
| `opt-skip` | `-19` (ENODEV) | **不是故障**。`alioth.opt` bit0 = `ALIOTH_OPT_NO_KGSL` 生效，主动跳过绑定（`adreno.c:1593-1598`），前面还会有 `alioth: vendor kgsl skipped by alioth.opt`。这一轮 `/dev/kgsl-3d0` **本来就不会出现**。 | 本轮不能判 kgsl。用 `opt=0000` 重打包再跑。 |
| `efuse` | `-2`/`-22`/`-517` 等 | `adreno_probe_efuse()`（`adreno.c:1553-1568`）失败：`adreno_read_speed_bin()` 或 nvmem `isense_slope` 读失败。注意 **`-ENOENT` 已被吃掉**（`ret && ret != -ENOENT`），所以不会以 `-2` 出现。 | 看紧邻的 dev_err；查 GPU 节点 `nvmem-cells` / `qcom,speed-bin`；`-517` 是 nvmem provider 还没起来。 |
| `identify` | 恒 `-19` | `adreno_identify_gpu()` 从 DT 读不到 chip id（`adreno.c:1617-1620` 无条件 `return -ENODEV`）。**这一行只有 -19 一种取值。** | 查 GPU 节点 `qcom,chipid`；本树是内置 DT，先确认 `dtb=` 戳对（AGENTS 5.3）。 |
| `of-power` | 各种 | `adreno_of_get_power()` 失败（`adreno.c:1622-1627`）：regulator / clock / 电压档 DT 不全，或 `-517` 依赖未就绪。 | 读紧邻 dev_err 的具体资源名；对照 `kona-gpu.dtsi`。 |
| `gmu` | `-6` (ENXIO) / `-517` / `-110` (ETIMEDOUT) | `gmu_core_probe()`（`kgsl_gmu_core.c`）。`-ENXIO` 初值且 **DT 里找不到 GMU 节点但特性要求 GPMU** 时返回（`ret = -ENXIO`，`node == NULL` 分支）；`-517` = GMU 自己的依赖（regulator/clk/icc）未就绪；`-110` = GMU 起来了但握手/启动超时。**a650 有 GMU，`-6` 等于 DT 丢了 gmu 节点。** | `-6` → 查 `kona-gpu.dtsi` 的 `qcom,gmu` 子节点是否被内置 DT 带上；`-517` → 查 defer 链（AGENTS 坑 12，用 `alioth-probe:`）；`-110` → 查 GMU 时钟/电源/固件，看 `kgsl_gmu.c` 的 dev_err。 |
| `register` | `-19` / device_create 的 errno | `_register_device()`（`kgsl.c:5386-5394`）：minor 耗尽（打 `kgsl: minor devices exhausted`，实测 `-ENODEV`）或 `device_create()` 失败（打 `kgsl: device_create(%s): %d`，返回值就是 `PTR_ERR`）。 | minor 耗尽说明有别的 kgsl 实例占号；`device_create` 失败多为 class/sysfs 问题，看紧随的 `pr_err` 具体码。 |
| `pwrctrl` | 各种 | `kgsl_pwrctrl_init()`（`kgsl.c:5401-5405`）：regulator / clk / OPP / `qcom,gpu-pwrlevels` 表不完整。 | 看 dev_err 里点名的 clk/regulator；对照 4.19 的同一 DT。 |
| `events-worker` | `-12` 等 | `kthread_create_worker(0,"kgsl-events")` 返回 `PTR_ERR`（`kgsl.c:5407-5414`），同时打 `Failed to create events worker ret=%d`。 | 内存/工作队列耗尽，基本只在内核本身出问题时出现。 |
| `mem-region` | 恒 `-19` | `devm_request_mem_region()` 返回 NULL（`kgsl.c:5418-5424`，`ret=-ENODEV`）：**GPU 寄存器区间已被别的驱动占用**。 | 查是否有第二个驱动也映射同一 reg（例如上游 adreno 若还匹配 `qcom,kgsl-3d0`，就是 AGENTS 4.7 第 1 条那个坑）。 |
| `ioremap` | 恒 `-19` | `devm_ioremap()` 返回 NULL（`kgsl.c:5426-5434`）：地址不可映射。 | 查 DT `reg` 是否落在合法 SOC 地址；与 `mem-region` 区分——那个是"被占"，这个是"映射不了"。 |
| `irq` | `-517` / `-22` / 其它 | `kgsl_request_irq()`（`kgsl.c:5342-5355`）：`platform_get_irq_byname()` 失败或 `devm_request_irq()` 失败（并打 `Unable to get interrupt %s: %d`）。**`-517` = irqdomain/中断控制器还没起来**（框架层 `of_irq_get()` 语义，**推测**但属标准行为）；**`-22` = DT `interrupt-names` 对不上**——驱动写死要 `"kgsl_3d0_irq"`（`adreno.c:65`），本树 `kona-gpu.dtsi:62` 正好是这个名字。 | `-517` → 等 GIC/irqchip probe，查 defer 链；`-22` → 对 DT 名（本树正常）；其它 → 看紧随的 `Unable to get interrupt` 行。 |
| `mmu` | **设计内不该出现** | 见下面专门说明。 | 见下。 |
| `dma-mask` | `-5` (EIO) | `dma_set_coherent_mask(dev, DMA_BIT_MASK(64))` 返回非 0（`kgsl.c:5458-5462`）。6.1 实现（`kernel/dma/mapping.c`）是 `if (!dma_supported(dev, mask)) return -EIO;`。 | 真出现说明该设备的 DMA mask 不支持 64 位；查 `of_dma_configure` 是否把它限成了 32 位。arm64 + DT 正常不会发生（**推测**）。 |
| `reclaim` | **恒 0，不该出现** | `kgsl_reclaim_init()`（`kgsl_reclaim.c:347`）在 6.1 里把 `KGSL_FLAG_PROCESS_RECLAIM` 分支**显式关掉后无条件 `return 0`**（源码注释：厂商 `proc_reclaim_notifier` 钩子在 6.1 不存在，宁可让 buffer 常驻也不半接线）。 | **看到 `reclaim` 行 = 这段代码被人改过**，先 review 改动再说。 |
| `done` | `0` | `kgsl_device_platform_probe()` 全通（`kgsl.c:5517`），字符设备应该已经出现。 | 下一跳看 `open`。注意：`done` 之后仍可能 `late-init` 失败。 |
| `platform_probe` | 非 0 | `adreno.c:1662-1667`：`kgsl_device_platform_probe()` 失败的**上层汇总**，会与上面某个 fine stage **同时出现**。 | 以上面那条 fine stage 为准，这条只用来确认失败层级。 |
| `late-init` | 非 0 | `adreno.c:1755-1761`：**在 `platform_probe` 成功之后**才失败的段——memstore 分配、`adreno_ringbuffer_probe()`、`adreno_dispatcher_init()`，失败后走 `out:` 回滚。 | 这一行前面必然已经有 `done ret=0`。看紧邻 dev_err：`-12` = memstore 分配失败（nommu 下要 phys-contig），`-ENODEV`/`-EINVAL` = ringbuffer/dispatcher。 |

#### `mmu` 这一行要特别说明（`实测`，与口头任务说明里的说法不同）

源码路径（`kgsl_mmu.c:741-772`）：

```c
for (i = 0; i < ARRAY_SIZE(kgsl_mmu_subtypes); i++) {
        ret = kgsl_mmu_subtypes[i].ops->probe(device);
        if (ret == 0) { ...; return mmu->mmu_ops->mmu_init(mmu); }   /* 成功路径 */
}
dev_err(device->dev, "mmu: couldn't detect any known MMU types\n");
return -ENODEV;
```

- `KGSL_IOMMU_VENDOR_SMMU_SUPPORTED=0` 时 `kgsl_iommu_probe()` 返回 `-ENODEV`（`kgsl_iommu.c:2769-2779`，**并打 `dev_info("vendor SMMU register API unavailable, using nommu")`**）。
- 循环**继续**到 `nommu`，`nommu_probe()` 恒 `return 0`（`kgsl_mmu.c:715-718`），`nommu_init()` 恒 `return 0`。
- 于是 **`kgsl_mmu_probe()` 返回 0** → `kgsl.c:5452` 的 `if (status != 0)` 不成立 → **`mmu` stage 行不会打印**。

**所以：**
1. **走 nommu 兜底的正确判据不是 `mmu ret=-19`，而是那条 `vendor SMMU register API unavailable, using nommu`（dev_info）以及随后健康出现的 `done ret=0` + `/dev/kgsl-3d0`。** 这条与 AGENTS 4.5「期望 kgsl 打 `vendor SMMU register API unavailable, using nommu`」一致，AGENTS 是对的。
2. 末尾那个 `return -ENODEV` 在当前配置下**不可达**（nommu 永远成功）。同理 `mmu_init` 失败也只可能来自 nommu，而它恒 0。
3. **结论：当前树上 `mmu` stage 行非 0 基本不可能出现。真出现 = 代码路径被改了（或有人把 hook 挪进了 `kgsl_iommu_probe`）。** 出现 `-19` 时不要当成"设计内"，要按"树被改过"查。
4. **真正的致命 MMU 失败会以别的形态出现**：iommu 若被选中并走到 `mmu_init` 失败，`kgsl_mmu_probe()` 会把 `mmu_init` 的返回码直接抛出来（这条路径 AGENTS 4.7 已记），此时 `mmu` 行才可能非 0——但我们 band-out 了 iommu，不会走到。

### 2.4 首条 ioctl / open 失败模式判读表

前提：`ret` 是 trace 里内核侧的值。用户态看到的是 glibc `errno`（对 `-515` 会变成 25）。

| 首条失败形态 | 含义 | 下一步动作 |
|---|---|---|
| **dump 里根本没有 `alioth: kgsl open`** | 用户态**压根没打开** `/dev/kgsl-3d0`。问题在 kgsl 之前：EGL 初始化更早的环节（`/dev/ion` 分配、`libgsl.so` 加载、`eglInitialize` 前的 context 创建）就失败了，或根本没走到 GL。 | 不要查 kgsl。先确认：① `/dev/kgsl-3d0` 节点是否存在（`done ret=0` 是否出现）；② `logw` 里有没有 `Failed to allocate ION memory`（libgsl 字符串实测存在，本树 ION 是 `drivers/misc/alioth_ion.c` 最小实现）；③ 走的那条线是否真是 GL（composer 的 layer-stitch 才用 EGL，见 AGENTS 10.2）。 |
| **`open` 行出现、`ret=0`，但后面一条 ioctl 都没有** | 用户态拿到了 fd，然后**没发任何 ioctl**。库里通常是「探测式 open 成功但后续初始化提前 return」，或 open 成功后进程就卡在自己的用户态逻辑（例如 dlopen 后符号解析失败、`mmap` 失败）。 | 看同一 tgid 的后续活动：`alioth: task` 里该进程栈在哪。若在 `futex_wait` 且没有 EGL 相关帧 → 不在内核侧，是用户态早退。 |
| **`open` 行出现但 `ret` 非 0** | open 明确失败。`kgsl.c:1269-1326` 的四个出口：`-19`（`kgsl: No device found`，minor 没对上）、`pm_runtime_get_sync` 的负值（打 `Runtime PM: Unable to wake up the device, rc = %d`）、`-12`（`device_private_create()` 返回 NULL）、或 `kgsl_open_device()` 的返回值（`ftbl->init` / `ftbl->start` 失败）。 | 按 ret 分：`-19` → 设备根本没注册成功（回去看 probe）；`-12` → 分配失败；其它 → 看紧随的 `Runtime PM` 或 adreno 的 start 报错。 |
| **压根没有 `open` 行，但进程确实在 `/dev/kgsl-3d0` 上** | 卡在 `open` **内部**还没返回。`kgsl_open()` 的 trace 在**函数末尾**（`kgsl.c:1325`，注释写明 "Exactly one trace per open: the earlier exits above return directly"），所以**卡住时不会有任何 open 行**。卡点最可能是 `kgsl_open_device()` → `ftbl->start()`（`kgsl.c:1228-1260`，首次 open 会走 `init`+`start`，要上电、起 GMU、建 ringbuffer）。 | 用 `alioth: task` 看该线程栈：在 `msleep`/mutex 里 → 卡 GPU 上电或 GMU 握手；和 `gmu`/`late-init` 那两行一起看。 |
| **`ioctl ... ret=-515`** | 内核两张表都不认这个命令号（`kgsl_ioctl.c:143` `nr >= len \|\| func == NULL` → `-ENOIOCTLCMD`；再兜底 `adreno_ioctl`，`adreno_ioctl.c` 只认 0x38/0x39/0x3a/0x3b/0x4b）。**这是 ABI 不匹配的硬信号**。 | 用第 1.3 节的表对 `nr`：若是 0x06/0x11/0x12/0x25/0x31/0x44 → 用户态走了 legacy 命令，判定它是否只是探测；若是**别的**号 → 用户态与内核 uapi 版本不同代（这份 libgsl 是 Android 13 的，检查跑的是不是同一代 vendor）。 |
| **`ioctl ... ret=-22`** (EINVAL) | 命令号认了，但**参数/结构体内容不合法**。注意一个反直觉点（实测）：`kgsl_ioctl_copy_in()`（`kgsl_ioctl.c:105-116`）按 `min(内核size, 用户size)` 拷贝，**用户传的结构体比内核小不会报 -EINVAL，会静默少拷**。所以 `-22` 多半来自 handler 内部的字段校验（非法 flag、越界 id、坏 gpuaddr），而不是"结构体大小对不上"。 | 用 `nr` 定位到具体 handler，看它 `return -EINVAL` 的条件。常见：`GPU_COMMAND` 的 flags/numcmds、`DRAWCTXT_CREATE` 的 flags、`GPUOBJ_*` 的 flags。 |
| **`ioctl ... ret=-19`** (ENODEV) | 设备侧不满足该操作的前提。典型：`adreno_process_perfcounter_del` 找不到计数器就 `return -ENODEV`（`adreno_ioctl.c:53`）；或对象（drawctxt/pagetable）已失效。 | 看是哪个 `nr`。若是 perfcounter 系（0x38/0x39/0x3a/0x3b）→ 多半无害；若是 `GPU_COMMAND`/`GPUOBJ_*` → 上下文没建好，回去看 `0x13 DRAWCTXT_CREATE` 有没有成功。 |
| **`ioctl ... ret=-14`** (EFAULT) | `copy_from_user`/`copy_to_user` 失败（`kgsl_ioctl.c:111`、`:126`）。纯用户态指针问题，**不是内核 bug**。 | 通常是 32/64 位兼容问题：如果跑的是 32 位进程而 `compat_ioctl` 路径没覆盖（`kgsl_ioctl.c:182-183` 只在 `is_compat_task()` 且 `ftbl->compat_ioctl != NULL` 时才走）。确认进程位数。 |
| **`ioctl ... ret=-110`** (ETIMEDOUT) | 等硬件/等 fence 超时。kgsl 里典型是 `waittimestamp` 系（0x07/0x16）或 `GPU_COMMAND` 同步等 ringbuffer 前进——**说明命令提交出去了但 GPU 没动**。 | 这条最值钱：配合 zap shader 风险看（AGENTS 4.7 第 3 条 / 4.8）。若前面 `done ret=0`、提交也成功但 `-110`，优先怀疑 CP 仍处于 secure 态（`RBBM_SECVID_TRUST_CONTROL=0` 兜底没生效）或 GMU/CP 没真正起来。 |
| **ioctl 都成功，随后进程卡在 futex** | 内核侧通关，卡在**用户态**。对 composer 就是已知的 `SyncTask<LayerStitchTaskCode>` 那条 condvar（AGENTS 4.1 / 10.2）。 | 用 `alioth: task` 确认 tgid 与栈。注意 `9dc517d54` 之后 task 探针按 TGID 抓 composer 全部线程，worker 改名也逃不掉。 |

### 2.5 `nr → 名字` 速查（`_IOC_NR`，实测）

**trace 打的是十进制**（`nr=%u`），但 uapi 头里写的是十六进制。下表**每行给出十进制 `nr=`（dump 里照抄可 grep）和十六进制（对头文件）**。`✗` = 内核不认（回 `-515`）。

| nr(十进制) | hex | 名字 | nr(十进制) | hex | 名字 |
|---|---|---|---|---|---|
| 2 | 02 | DEVICE_GETPROPERTY | 53 | 35 | GPUMEM_FREE_ID |
| 6 | 06 | DEVICE_WAITTIMESTAMP ✗ | 54 | 36 | GPUMEM_GET_INFO |
| 7 | 07 | DEVICE_WAITTIMESTAMP_CTXTID | 55 | 37 | GPUMEM_SYNC_CACHE |
| 16 | 10 | RINGBUFFER_ISSUEIBCMDS（内核支持，但 libgsl 不走它，见 1.4） | 56 | 38 | PERFCOUNTER_GET（adreno 兜底） |
| 17 | 11 | CMDSTREAM_READTIMESTAMP ✗ | 58 | 3a | PERFCOUNTER_QUERY（adreno 兜底） |
| 18 | 12 | CMDSTREAM_FREEMEMONTIMESTAMP ✗ | 59 | 3b | PERFCOUNTER_READ（adreno 兜底） |
| 19 | 13 | DRAWCTXT_CREATE | 60 | 3c | GPUMEM_SYNC_CACHE_BULK |
| 20 | 14 | DRAWCTXT_DESTROY | 61 | 3d | SUBMIT_COMMANDS |
| 21 | 15 | MAP_USER_MEM | 64–67 | 40–43 | SYNCSOURCE_CREATE / DESTROY / CREATE_FENCE / SIGNAL_FENCE |
| 22 | 16 | READTIMESTAMP_CTXTID | 68 | 44 | CFF_SYNC_GPUOBJ ✗ |
| 23 | 17 | FREEMEMONTIMESTAMP_CTXTID | 69 | 45 | GPUOBJ_ALLOC |
| 32 | 20 | SHAREDMEM_FROM_PMEM | 70 | 46 | GPUOBJ_FREE |
| 33 | 21 | SHAREDMEM_FREE | 71 | 47 | GPUOBJ_INFO |
| 36 | 24 | SHAREDMEM_FLUSH_CACHE | 72 | 48 | GPUOBJ_IMPORT |
| 37 | 25 | DRAWCTXT_SET_BIN_BASE_OFFSET ✗ | 73 | 49 | GPUOBJ_SYNC |
| 46 | 2e | CMDWINDOW_WRITE ✗ | 74 | 4a | **GPU_COMMAND（提交）** |
| 47 | 2f | GPUMEM_ALLOC | 75 | 4b | PREEMPTIONCOUNTER_QUERY（adreno 兜底） |
| 48 | 30 | CFF_SYNCMEM ✗ | 76 | 4c | GPUOBJ_SET_INFO |
| 49 | 31 | CFF_USER_EVENT ✗ | 80–85 | 50–55 | SPARSE_* / GPU_SPARSE_COMMAND |
| 50 | 32 | SETPROPERTY | 87 | 57 | GPU_AUX_COMMAND |
| 51 | 33 | TIMESTAMP_EVENT | 88–93 | 58–5d | TIMELINE_* |
| 52 | 34 | GPUMEM_ALLOC_ID | | | |

表长度 = **94**（最大索引 0x5d + 1，由指定初始化决定）；**`nr >= 94` 直接 `-ENOIOCTLCMD`**。

---

## 3. 与 AGENTS.md 的对照（只列，不擅自改）

### 3.1 需要**补充** AGENTS 4.7 的一点

AGENTS 4.7 写「`kgsl_iommu_probe()` 返回 `-ENODEV`，让 `kgsl_mmu_probe()` 走 nommu 兜底」——**正确**。但漏了判读层面的后果：**这条路径结束时 `kgsl_mmu_probe()` 返回 0，所以新增的 `mmu` stage 行不会打印**。只按"等 `mmu ret=-19`"去看 dump 会永远等不到，并误以为 mmu 没执行。
建议补一句判据：**band-out 的唯一正字标记是 dev_info `vendor SMMU register API unavailable, using nommu`（`kgsl_iommu.c:2776-2777`），不是 trace 行。**
（AGENTS 4.5 里"期望 kgsl 打 vendor SMMU register API unavailable, using nommu"这句是对的，两节说法需要统一。）

### 3.2 与 AGENTS 4.6 的关系：**证实，并可以加固**

- 「`/vendor/lib64/libgsl.so` 里有 `/dev/kgsl-3d0`、`/dev/kgsl-2d0`、`/sys/class/kgsl/kgsl-3d0/snapshot`」→ **实测成立**，另外还有 `/dev/kgsl-2d1`、`/dev/ion`、`/sys/kernel/debug/kgsl/proc/%d/mem`。
- 「libEGL_adreno.so 与 libGLESv2_adreno.so 都加载 libgsl.so」→ **实测成立**（两者 `DT_NEEDED` 均含 `libgsl.so`）。
- 「从不打开 `/dev/dri/renderD128`」→ **实测成立**：整个 `libgsl.so` 里 `renderD`/`/dev/dri`/`drm` 字符串为 0。
- **可补一条 AGENTS 没有的**：libgsl 还依赖 `/dev/ion`（且有 `ulimit -n 2048` 的 FD 上限提示）。本树 ION 是极小实现（`drivers/misc/alioth_ion.c`），**这是"根本没出现 kgsl open"时最该先查的前置**，AGENTS 目前把 ION 只当作已完成的 TEE 附属项（6.2）。

### 3.3 与 AGENTS 4.8（zap shader / SMMU）的关系：**需要补一条判读判据**

4.8 说「zap 正确路线需要 `qcom_scm` 可用 + PAS ID 13 + `a650_zap.mdt`」，4.7 说降级后「TZ 若写保护 `RBBM_SECVID_TRUST_CONTROL`，CP 留 secure，**首次 ringbuffer 提交会 fault**」。
**我的表要补的判据**：这条风险的**可观测形态**不是 probe 失败，而是「probe `done ret=0` + 首个 `nr=74`(0x4a GPU_COMMAND) 也返回 0 + 之后出现 `ret=-110` 或 GPU fault/hang」。也就是说 **zap 失败不会有自己的 stage 行**，只能从提交后的超时/挂死去反推。建议 AGENTS 4.7 的 zap 条目写明这个观测点，否则上机时容易误判成"kgsl 没起来"。

### 3.4 与 AGENTS 4.6 的**冲突/待确认**

4.6 的结论是"保留厂商用户态、搬 kgsl"，但我的普查显示 **libgsl 引用 `/dev/kgsl-2d0`、`/dev/kgsl-2d1`**，而本树 `drivers/gpu/msm/` 搬的是 3D 侧（`CONFIG_QCOM_KGSL`），**没有 2D 引擎（kgsl-2d）对应的字符设备注册**。
**推测（未验证）**：2D 节点只在 `libgsl` 的特定路径（如某些 gralloc/合成路径）才打开，缺它不一定致命；但**如果 dump 里出现"打开 `/dev/kgsl-2d0` 失败"类日志，那就是 AGENTS 4.6 没算到的一块**，需要决定是否补 kgsl-2d。

### 3.5 与 AGENTS 4.1 / 10.2（composer futex）的关系

一致，无冲突。我的表只是把它归到「ioctl 都成功、卡在用户态 futex」一行，并强调**内核侧全绿时不要再往 kgsl 查**。

---

## 4. 未验证 / 不放心的点

1. **vendor 版本可能不同代**。抽出来的 libgsl 来自 `OS1.0.6.0.TKHCNXM`（Android 13）。设备当前 vendor 若不是这一版，ioctl 集合可能略有差异（尤其 1.3 里那 6 个 legacy 命令是否真被调用）。我**没有**在真机上验证过这份 .so 就是跑的那一份。
2. **调用点数量 ≠ 运行时会走**。41 个命令号是从反汇编的 90 个调用点解出来的静态集合；哪些在 alioth 正常启动时真会发，**没有运行时证据**（本轮 dump 还没到）。2.2 的"期望序列"是**推测**。
3. **哪 6 个 legacy 命令是否致命，未验证**。我只确认了内核会回 `-515`，没有验证 libgsl 收到 `-515` 后的行为（是否 fallback、是否放弃）。
4. **`irq -517` 的解释是框架语义推测**，不是本树实测（本树没有带 kgsl 的 dump）。
5. **`gmu -110` 的具体触发点没读到**。我只确认了 `-ENXIO` 的确定来源（`gmu_core_probe` 初值 + 无 GMU 节点分支）和 `-517/-110` 的可能来源，**没有**逐个追 `gmu_core_ops->probe` 的实现。
6. **`dma-mask -EIO` 与 `late-init` 各错误码**：前者按 6.1 `kernel/dma/mapping.c` 的实现推断"arm64 正常不会发生"，后者没有逐行确认 memstore/ringbuffer/dispatcher 各自可能返回什么。
7. **`nr=16`(ISSUEIBCMDS) 与 `nr=61`(SUBMIT_COMMANDS) 我判定"libgsl 不走"**，依据是反汇编里解不出这两个立即数 + `ioctl_kgsl_cmdstream_issueibcmds` 是转调 `gpu_command` 的空壳。但**名字串存在**，不排除有我没覆盖到的调用点（90 个点里还有 2 处常量没解出来：`ioctl_kgsl_perfcounter_deselect`、`ioctl_kgsl_sharedmem_cacheoperation_bulk`）。
8. **`kgsl.opt` 默认值/`pack2.py` 的 opt 字段**是横向队友（task-1/task-4）在写，我**没有**验证过 `opt=0000` 时 4 个 bit 全清、以及 dump 头部 `gate=/opt=` 真的会打出来。上机前请以 `verdict.py` / dump 头实际内容为准。
9. **super.img 的 LP 元数据布局**是我按实际字节推出来的（magic 扫描定位到 12288，两个 32 字节 SHA256 checksum 字段），与 liblp 公开结构体的常见描述有差异；我以**字节实测**为准，没有用 liblp 源码逐字段核对。抽出的 libgsl.so 是完整 ELF 且能正常反汇编，说明这套解析在本文件上是对的。

---

## 附：复现命令

```bash
cd /home/devxi/alioth-kernel-4.19-to-6.1/alioth-6.1

# 1) 指纹
strings -a /tmp/libgsl.so | grep -E '^/dev/|^/sys/' | sort -u
strings -a /tmp/libgsl.so | grep -iE 'renderD|/dev/dri|drm'      # 期望：空

# 2) 命令号（用仓库自己的 uapi 头算，不靠背）
cp include/uapi/linux/msm_kgsl.h /tmp/inc/
gcc -I/tmp/inc -o /tmp/ioctlnum /tmp/ioctlnum.c                  # 打印 0x%08x / nr / size / name

# 3) libgsl 实际发的号（MOVZ/MOVK 常量传播，注意去掉 objdump 行尾注释）
~/toolchains/clang-14.0.6/bin/aarch64-linux-gnu-objdump -d --no-show-raw-insn /tmp/libgsl.so > /tmp/gsl.dis
#    派发器在 0x1eac98，ioctl@plt 在 0x204f10

# 4) 内核侧证据
sed -n '5386,5529p' drivers/gpu/msm/kgsl.c        # probe 各 stage + 返回码
sed -n '1570,1764p' drivers/gpu/msm/adreno.c      # 前置 stage + opt-skip + late-init
sed -n '741,772p'   drivers/gpu/msm/kgsl_mmu.c    # nommu 兜底的真正返回路径
sed -n '2769,2779p' drivers/gpu/msm/kgsl_iommu.c  # band-out + dev_info 字符串
sed -n '141,143p'   drivers/gpu/msm/kgsl_ioctl.c  # -ENOIOCTLCMD 条件
sed -n '52,53p'     fs/ioctl.c                    # -515 → -25 的改写
sed -n '2813,2849p' drivers/soc/qcom/alioth_bootlog.c  # trace 格式与预算
```
