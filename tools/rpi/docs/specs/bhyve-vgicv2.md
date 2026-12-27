# FreeBSD arm64 `vmm`/`bhyve` vGICv2 支援設計規格書（Raspberry Pi 5 / GIC-400）

> 狀態：已實作，QEMU 與 Pi 5 實機測試通過，虛擬機網路未測（2026-12-25）。以下是動工前的設計，實作有幾處不同，以 `vgic_v2.c` 為準：`vgic` 是 GIC 的子裝置並自行配置 GICH/GICV；只有 GICV 的第一頁直接給 guest 使用，第二頁（`GICC_DIR`）以軟體模擬；LR 依中斷優先權分配。
> 目標平台：Raspberry Pi 5（BCM2712，ARM GIC-400 / GICv2 + Virtualization Extensions）
> 相關模組：`src/sys/arm64/vmm/`、`src/sys/arm/arm/gic*.{c,h}`、`src/lib/libvmmapi/`、`src/usr.sbin/bhyve/aarch64/`

---

## 1. 背景與問題定義

目前 FreeBSD arm64 的 `vmm`/`bhyve` 僅實作兩個虛擬中斷控制器後端：

- `vgic_v3`（`src/sys/arm64/vmm/io/vgic_v3.c`）：支援 GICv3/v4（透過 EL2 `ICH_*_EL2` system registers）。
- `vgic_v5`（`src/sys/arm64/vmm/io/vgic_v5.c`）：支援 GICv5（可選回退 `vgic_v3` legacy mode）。

Raspberry Pi 5（BCM2712）搭載的是 **ARM GIC-400**（GICv2 架構含 Virtualization Extensions）。檢視 `src/sys/contrib/device-tree/src/arm64/broadcom/bcm2712.dtsi` lines 337–348，硬體資源如下：

```dts
gicv2: interrupt-controller@7fff9000 {
    compatible = "arm,gic-400";
    reg = <0x7fff9000 0x1000>,   /* GICD: Distributor (4 KiB) */
          <0x7fffa000 0x2000>,   /* GICC: CPU Interface (8 KiB) */
          <0x7fffc000 0x2000>,   /* GICH: Hypervisor Virtual Interface Control (8 KiB) */
          <0x7fffe000 0x2000>;   /* GICV: Virtual CPU Interface (8 KiB) */
    interrupt-controller;
    #address-cells = <0>;
    interrupts = <GIC_PPI 9 (GIC_CPU_MASK_SIMPLE(4) | IRQ_TYPE_LEVEL_HIGH)>;
    #interrupt-cells = <3>;
};
```

| 區域 | 偏移（BCM2712） | 大小 | 用途 |
| :--- | :--- | :--- | :--- |
| `GICD` | `0x7fff9000` | `0x1000` | Host Distributor（vGICv2 以 Stage-2 trap 模擬） |
| `GICC` | `0x7fffa000` | `0x2000` | Host CPU Interface |
| `GICH` | `0x7fffc000` | `0x2000` | Hypervisor Virtual Interface Control（EL1/EL2 管理 LR / HCR / VMCR / MISR） |
| `GICV` | `0x7fffe000` | `0x2000` | Virtual CPU Interface（透過 Stage-2 1:1 映射給 Guest 的 `GICC` 位址） |
| Maint IRQ | `GIC_PPI 9`（IRQ 25） | 1 PPI | Maintenance Interrupt，`IRQ_TYPE_LEVEL_HIGH` |

在現行程式碼中，若於 RPi5 載入 `vmm.ko`：
1. `arm_gic_read_ivar()`（`src/sys/arm/arm/gic.c:536-538`）將 `GIC_IVAR_VGIC` 硬編碼回傳 `0`。
2. `gic_fdt_attach()`（`src/sys/arm/arm/gic_fdt.c`）不會建立名為 `"vgic"` 的 child device，也不會保存 `GICH`/`GICV` resource。
3. `vmmops_modinit()`（`src/sys/arm64/vmm/vmm_arm64.c:251-254`）因 `!vgic_present()` 直接回傳 `ENODEV`。
4. `vmm_hyp_reg_store_vgic()` / `vmm_hyp_reg_restore_vgic()`（`src/sys/arm64/vmm/vmm_hyp.c`）無條件存取 `ICH_*_EL2` system registers，這在 GICv2-only 硬體（`ID_AA64PFR0_EL1.GIC == 0`）上會觸發 Undefined Instruction（EL2 trap panic）。

### 1.1 非目標（Non-Goals）
- 不支援無 Virtualization Extensions 的 GICv1/純 GICv2 硬體（必須有 `GICH` + `GICV`）。
- 不支援 Group 0 Secure 中斷或 `GICv2M` MSI（初期僅支援 wired SPI/PPI/SGI，`inject_msi` 回傳 `EINVAL`）。
- 不支援 live migration / snapshot save-restore（保留擴充介面即可）。

---

## 2. 現有架構盤點與缺口分析

### 2.1 `vgic_if.m` 介面相容性評估

檢視 `src/sys/arm64/vmm/io/vgic_if.m`（lines 1–108），既有 13 個 methods 皆已完全與硬體世代解耦，**無需修改 `vgic_if.m` 簽章**即可容納新的 `vgic_v2.c` 後端：

| `vgic_if.m` Method | `vgic_v2.c` 對應職責 |
| :--- | :--- |
| `init(dev)` | 讀取 `GICH_VTR` 取得 `ListRegs`（GIC-400 為 4 組）、`PRIbits`、`PREbits`、`SEIS` |
| `attach_to_vm(dev, hyp, descr)` | 驗證 `descr->ver.version == 2`、對齊檢查、註冊 `GICD` Stage-2 MMIO trap、將 host `GICV` 實體頁以 Stage-2 map 至 guest `gicc_start` |
| `detach_from_vm(dev, hyp)` | 解除 guest `GICV` Stage-2 mapping、釋放 `irqs` 陣列與 spinlocks |
| `vminit(dev, hyp)` | 初始化 VM-wide `struct vgic_v2` |
| `cpuinit(dev, hypctx)` | 初始化 per-vCPU `private_irqs[32]`、`lr_mtx`、`irq_act_pend`、`gich_hcr`/`gich_vmcr`/`gich_lr[4]` 初始值 |
| `cpucleanup(dev, hypctx)` | 銷毀 `private_irqs` 的 spinlocks、`lr_mtx`、釋放記憶體 |
| `vmcleanup(dev, hyp)` | 空實作（資源於 `detach_from_vm` 釋放） |
| `max_cpu_count(dev, hyp)` | 回傳 `min(vm_get_maxcpus(hyp->vm), GIC_MAXCPU)`（GICv2 上限 8 vCPU） |
| `has_pending_irq(dev, hypctx)` | 檢查 `irq_act_pend` TAILQ 是否非空（需持 `lr_mtx`） |
| `inject_irq(dev, hyp, vcpuid, irqid, level)` | 處理 SGI/PPI/SPI 注入，更新 `pending`/`level` 並加入目標 vCPU `irq_act_pend`，必要時 `vcpu_notify_event()` |
| `inject_msi(dev, hyp, msg, addr)` | 回傳 `EINVAL`（GICv2 無內建 ITS / `GICD_SETSPI_NSR`） |
| `flush_hwstate(dev, hypctx)` | 將 `irq_act_pend` 中的中斷寫入 `GICH_LRn` 並同步 `GICH_HCR`/`GICH_VMCR`/`GICH_APR` |
| `sync_hwstate(dev, hypctx)` | 從 `GICH_LRn` / `GICH_ELSR0` / `GICH_MISR` 讀回狀態，更新 `active`/`pending` 並清理已完成項目 |
| `get_version(dev)` | 回傳 `2` |

### 2.2 `vgic_internal.h` 資料結構擴充

在 `src/sys/arm64/vmm/io/vgic_internal.h` 新增 `struct vgic_v2_irq`（或共用精簡版 `struct vgic_irq`；考量不侵擾 upstream `vgic_v3`，建議獨立 `struct vgic_v2_irq` 或最小化共用）、`struct vgic_v2`、`struct vgic_v2_cpu`，並加入 `struct vgic` 與 `struct vgic_cpu` 的 union：

```c
struct vgic_v2_irq {
    TAILQ_ENTRY(vgic_v2_irq) act_pend_list;
    struct mtx irq_spinmtx;
    uint8_t  target_mask;   /* GICD_ITARGETSR 8-bit CPU mask (bit0..7) */
    int      target_vcpu;   /* 快取的目標 vCPU ID（單目標快速路徑） */
    uint32_t irq;
    bool     active;
    bool     pending;
    bool     enabled;
    bool     level;
    bool     on_aplist;
    uint8_t  priority;
    uint8_t  config;        /* VGIC_CONFIG_LEVEL (0x0) / VGIC_CONFIG_EDGE (0x2) */
    uint8_t  sgi_source;    /* SGI 來源 CPU ID (0..7)，寫入 GICH_LR.CPUID */
};

struct vgic_v2 {
    struct mtx          dist_mtx;
    uint64_t            dist_start;
    uint64_t            dist_end;
    uint64_t            cpu_start;   /* guest GICC (mapped to host GICV) */
    uint64_t            cpu_end;
    uint32_t            gicd_ctlr;
    struct vgic_v2_irq *irqs;        /* SPIs (32..VGIC_V2_NIRQS-1) */
};

struct vgic_v2_cpu {
    struct mtx          lr_mtx;
    struct vgic_v2_irq *private_irqs; /* SGIs + PPIs (0..31) */
    TAILQ_HEAD(, vgic_v2_irq) irq_act_pend;
    uint32_t            gich_hcr;
    uint32_t            gich_vmcr;
    uint32_t            gich_apr;
    uint32_t            gich_lr[VGIC_V2_MAX_LRS]; /* GIC-400 為 4，上限 64 */
    u_int               lr_used_mask;
    bool                lr_overflow;
};
```

> **設計重點**：GICv2 的 `GICH_*` 是 **MMIO 暫存器**（而非 EL2 system register），可在 EL1 host kernel 直接以 `bus_read_4`/`bus_write_4` 存取，因此 `gich_lr[]`、`gich_hcr`、`gich_vmcr`、`gich_apr` **不需要**放進 `struct hypctx::sys_regs[]`（也不受 `VNCR_PAGE_SIZE` 限制）。

### 2.3 Host `gic.c` / `gic_fdt.c` 必要修改

1. **修正 `GIC_IVAR_HW_REV` 與 `GIC_IVAR_VGIC`（`src/sys/arm/arm/gic.c`）**：
   - 現況 `arm_gic_read_ivar()` line 527 回傳 `GICD_IIDR_VAR(sc->gic_iidr)`（對 GIC-400 而言是 `0`，而非架構版本 `2`）。
   - 現況 line 537 將 `GIC_IVAR_VGIC` 硬編碼為 `0`。
   - **修改建議**：
     - 在 `struct arm_gic_softc`（`src/sys/arm/arm/gic.h`）增加 `bool has_vgic;`、`struct resource *gic_res[5];`（保留 `GIC_RES_DIST=0`, `GIC_RES_CPU=1`, `GIC_RES_PARENT=2`, 新增 `GIC_RES_HYP=3` (`GICH`), `GIC_RES_VCPU=4` (`GICV`)）。
     - 或維持 `arm_gic_spec` 相容性，在 `gic_fdt.c` 針對 `compatible == "arm,gic-400"` / `"arm,cortex-a15-gic"` / `"arm,cortex-a7-gic"` 嘗試 alloc `SYS_RES_MEMORY` rid 2 (`GICH`)、rid 3 (`GICV`) 及 `SYS_RES_IRQ` rid 0（maintenance IRQ）。
     - 若 `GICH`、`GICV` 與 maintenance IRQ 皆存在，於 `gic_fdt_attach()` 呼叫 `device_add_child(dev, "vgic", DEVICE_UNIT_ANY)`，並透過 `bus_read_ivar` 回傳 `GIC_IVAR_VGIC = 1`（代表有 vGIC 能力）與新增 `GIC_IVAR_HW_REV = 2`（或在 `vgic_v2_probe()` 中額外區分 GICv2，避免影響既有的 `arm_gic` 使用者）。
     - **重要檢查**：確認 `arm_gic_attach()` 針對 `gic_res[2]`（原本用作非 root PIC 的 parent interrupt）不會與 `gic_fdt.c` 中 `GIC_PPI 9`（maintenance IRQ）衝突。在 `bcm2712.dtsi` 中 `gicv2` 是 root PIC（無 `interrupt-parent`），但它的 `interrupts` 屬性定義了 maintenance IRQ (`GIC_PPI 9`)。現行 `gic_fdt.c:155` 在 root PIC 路徑下完全忽略了 `gic_res[2]`，剛好可直接轉交給 `vgic_v2` 子裝置使用！

2. **暴露 `GICH` / `GICV` 資源給 `vgic_v2`**：
   - 在 `src/sys/arm/arm/gic_if.m` 或透過 `bus_get_resource()` / `GIC_IVAR_*` 取得：
     - `GICH` 的 `bus_space_tag_t` / `bus_space_handle_t`（供 EL1 `bus_read_4`/`bus_write_4` 直接存取，無需在 EL2 額外 mapping）。
     - `GICV` 的 **實體位址（`vm_paddr_t`）與大小（`0x2000`）**（供 `pmap_enter()` Stage-2 映射至 guest `cpu_start`）。
     - 注意：GIC-400 的 `GICV` 在 BCM2712 上為 `0x2000`（8 KiB），但實際 `GICC_CTLR..GICC_ABPR` 都在前 `0x1000`（4 KiB）內，且 `GICC_DIR` 在 `0x1000`（第二頁）。Stage-2 必須映射完整 `0x2000`（2 個 4K pages；若 host 使用 16K page kernel 則須特別注意對齊，見第 7 節開放決策）。

---

## 3. GICv2 虛擬化暫存器設計（`vgic_v2_reg.h`）

### 3.1 Host `GICH_*` 暫存器（MMIO，基底為 `GICH`）

| Offset | 名稱 | 存取 | 用途與關鍵欄位 |
| :--- | :--- | :--- | :--- |
| `0x000` | `GICH_HCR` | R/W | bit0 `En`、bit1 `UIE`（Underflow IRQ）、bit2 `LRENPIE`（LR Not Present）、bit3 `NPIE`（No Pending）、bit[7:4] `VGRP{0,1}{E,D}IE`、bit[31:27] `EOICount` |
| `0x004` | `GICH_VTR` | RO | bit[5:0] `ListRegs`（實數 - 1，GIC-400 為 3 → 4 個 LR）、bit[25:23] `PREbits`、bit[28:26] `PRIbits` |
| `0x008` | `GICH_VMCR` | R/W | bit0 `VEnGrp0`、bit1 `VEnGrp1`、bit2 `VAckCtl`、bit3 `VFIQEn`、bit4 `VCBPR`、bit9 `VEOIM`、bit[20:18] `VBPR1`、bit[23:21] `VBPR0`、bit[31:24] `VPMR` |
| `0x010` | `GICH_MISR` | RO | bit0 `EOI`、bit1 `U`、bit2 `LRENP`、bit3 `NP`、bit[7:4] `VGRP*` |
| `0x020` | `GICH_EISR0` | RO | LR 0–31 的 EOI 維護中斷狀態 bitmap（對應 `LR.EOI==1` 且已 deactivate） |
| `0x030` | `GICH_ELSR0` | RO | LR 0–31 的空閒狀態 bitmap（1=empty） |
| `0x0f0` | `GICH_APR` | R/W | Active Priorities Register（GIC-400 為 32-bit，單一暫存器） |
| `0x100 + 4*n` | `GICH_LR(n)` | R/W | bit[9:0] `VirtualID`、bit[12:10] `CPUID`（SGI 來源）、bit[19:10] `PhysicalID`（`HW==1` 時）、bit19 `EOI`（`HW==0` 時）、bit[27:23] `Priority`（5 bits）、bit[29:28] `State`（`00`=Invalid、`01`=Pending、`10`=Active、`11`=Pending+Active）、bit30 `Grp1`、bit31 `HW` |

### 3.2 Guest `GICD_*` 模擬暫存器（Stage-2 Trap）

`vgic_v2.c` 直接複用 `vgic.c` 的 `struct vgic_register` 分派框架（`vgic_register_read`/`vgic_register_write`）：

- `GICD_CTLR` (`0x000`)：支援 bit0 `EnableGrp0` / bit1 `EnableGrp1`（或簡化單一 Enable）。
- `GICD_TYPER` (`0x004`)：`ITLinesNumber`（例如 `howmany(256, 32) - 1` = 7，支援 256 IRQs；或對齊 RPi5）、`CPUNumber = max_cpus - 1`（上限 7）。
- `GICD_IIDR` (`0x008`)：回傳 `0x0200043b`（Arm GICv2）。
- `GICD_IGROUPR` (`0x080`)：RAZ/WI（單一 non-secure 視角）。
- `GICD_ISENABLER` / `GICD_ICENABLER` (`0x100` / `0x180`)：**注意與 GICv3 不同**，暫存器 0（bit 0–31）即代表 **目前存取 vCPU 的 private SGI/PPI**（banked per-vCPU）。
- `GICD_ISPENDR` / `GICD_ICPENDR` (`0x200` / `0x280`)：同上，index 0 為 banked per-vCPU。
- `GICD_ISACTIVER` / `GICD_ICACTIVER` (`0x300` / `0x380`)：同上，index 0 為 banked per-vCPU。
- `GICD_IPRIORITYR` (`0x400`)：支援 8-bit 與 32-bit 存取；index 0–7 為 banked per-vCPU；有效位元為 `[7:3]`（5-bit priority，mask `0xf8`）。
- `GICD_ITARGETSR` (`0x800`)：支援 8-bit 與 32-bit 存取；index 0–7（SGI/PPI）唯讀回傳 `1 << current_vcpuid`（4 份複製）；SPI（`n >= 32`）可讀寫，決定 `target_mask`。
- `GICD_ICFGR` (`0xc00`)：SGI（0–15）唯讀 edge（`0x2`）；PPI（16–31）唯讀 level（`0x0`）；SPI（32+）可讀寫 level/edge。
- `GICD_SGIR` (`0xf00`)：WO，寫入時依 `TargetListFilter`（`00`=target list、`01`=all except self、`10`=self only）向目標 vCPU 注入 SGI `INTID = wval & 0xf`，並記錄 `sgi_source = current_vcpuid`。
- `GICD_CPENDSGIR` / `GICD_SPENDSGIR` (`0xf10` / `0xf20`)：初期可先支援或 RAZ/WI（Linux/FreeBSD guest 皆主要透過 `GICD_SGIR`）。
- `GICD_PIDR2` (`0xfe8`)：回傳 `0x2 << 4`（GICv2 arch revision）。

---

## 4. `vmm_hyp.c`、`vmm_arm64.c`、`vmm_sys_regs.c`、`bhyve` 變更評估

### 4.1 `vmm_hyp.c` 與 `vmm_arm64.c`（關鍵防護）

檢視 `src/sys/arm64/vmm/vmm_arm64.c:550-561`：
```c
get_kernel_reg(ID_AA64PFR0_EL1, &idreg);
if (ID_AA64PFR0_GIC_VAL(idreg) >= ID_AA64PFR0_GIC_CPUIF_EN)
    hyp->feats |= HYP_FEAT_GICV3_OR_LEGACY;
```
在 GICv2-only 的 BCM2712 上，`ID_AA64PFR0_EL1.GIC == 0`，因此 `HYP_FEAT_GICV3_OR_LEGACY` 與 `HYP_FEAT_GICV5` **皆不會被設定**！

這意味著 `vmm_hyp.c` 中：
1. `vmm_hyp_reg_store_vgic()` line 297 和 `vmm_hyp_reg_restore_vgic()` line 656 **無條件執行了 `ich_vmcr_el2` 讀寫**！必須改為：
   ```c
   if (hyp->feats & (HYP_FEAT_GICV3_OR_LEGACY | HYP_FEAT_GICV5))
       hypctx_write_sys_reg(hypctx, HOST_ICH_VMCR_EL2,
           READ_SPECIALREG(ich_vmcr_el2));
   ```
   （restore 路徑同理）。
2. `vgic_v2` 的 `GICH_*` **完全在 EL1 透過 MMIO 讀寫**，因此 `vmm_hyp.c` **不需要**新增任何 `GICH_*` world-switch 程式碼！
3. `vmm_hyp.c` 的 `vmm_hyp_read_reg(HYP_REG_ICH_VTR)` 只會在 `vgic_v3_init()` 被呼叫，不會在 `vgic_v2_init()` 被呼叫。
4. `vmmops_run()`（`vmm_arm64.c:1209-1215`）已是在 `intr_disable()` 保護下依序呼叫：
   - `vgic_flush_hwstate(hypctx);` → EL1 寫入 `GICH_HCR`, `GICH_VMCR`, `GICH_APR`, `GICH_LR(0..N-1)`
   - `excp_type = vmm_enter_guest(hyp, hypctx);`
   - `vgic_sync_hwstate(hypctx);` → EL1 讀回 `GICH_LR(0..N-1)`, `GICH_ELSR0`, `GICH_EISR0`, `GICH_MISR`, `GICH_APR`, `GICH_VMCR`
   - `vtimer_sync_hwstate(hypctx);`
   這個呼叫時序對 GICv2 MMIO **天然安全且完全不需要改動 `vmmops_run()`**！

### 4.2 `vmm_sys_regs.c`
`vmm_read_id_aa64pfr0_el1()`（line 208）：當 `vgic_ver == 2` 時，`else` 分支已會正確清除 `ID_AA64PFR0_GIC_MASK` 並回傳 `ID_AA64PFR0_GIC_CPUIF_NONE`，無需修改。

### 4.3 `struct vm_vgic_descr` / `libvmmapi` / `bhyve` FDT

1. **`src/sys/arm64/include/vmm_dev.h`**：
   ```c
   struct vm_vgic_descr {
       struct vm_vgic_version ver;
       union {
           struct {
               uint64_t dist_start;
               uint64_t dist_size;
               uint64_t redist_start;
               uint64_t redist_size;
           } v3_regs;
           struct {
               uint64_t dist_start;
               uint64_t dist_size;
               uint64_t cpu_start;
               uint64_t cpu_size;
           } v2_regs;
       };
   };
   ```
   （`v2_regs` 與 `v3_regs` 大小完全一致，不破壞 ABI。）

2. **`src/lib/libvmmapi/aarch64/vmmapi_machdep.c`**：
   - 新增 `vm_get_vgic_version(struct vmctx *ctx, u_int *version)` 或擴充 `vm_attach_vgic()` 支援 `ver.version == 2`（將參數寫入 `vgic.v2_regs`）。

3. **`src/usr.sbin/bhyve/aarch64/fdt.c` & `bhyverun_machdep.c`**：
   - 在 `bhyverun_machdep.c` 查詢 `VM_GET_VGIC_VERSION`：
     - 若為 `3`：維持現行 `fdt_add_gic()`（`"arm,gic-v3"`, `GICD` + `GICR` + `mbi-ranges`）。
     - 若為 `2`：呼叫 `fdt_add_gic_v2(GICV2_DIST_BASE, 0x1000, GICV2_CPU_BASE, 0x2000)`：
       - `compatible = "arm,gic-400"`, `"arm,cortex-a15-gic"`
       - `interrupt-controller;`
       - `#interrupt-cells = <3>;`
       - `reg = <dist_base 0x1000>, <cpu_base 0x2000>;`
       - **不**加入 `msi-controller` / `mbi-ranges`。
       - `pci_irq` 改用純 INTx SPI（不產生 MSI parent）。

---

## 5. 核心執行機制設計

### 5.1 SGI / PPI / SPI 路由
- **SGI（0–15）**：edge-triggered、banked per-vCPU；來源由 `GICD_SGIR` 寫入觸發。`GICH_LR.CPUID` 填入 `irq->sgi_source`（3-bit，上限 8 vCPU）。
- **PPI（16–31）**：banked per-vCPU，預設 level-triggered。主要消費者為 `vtimer`（virtual timer IRQ 27、emulated physical timer IRQ 30）。
- **SPI（32–`VGIC_V2_NIRQS-1`）**：VM-wide 共享。`GICD_ITARGETSR` 為 8-bit CPU mask；若設定多個位元，初期選取最低有效位元（`ffs(target_mask) - 1`）作為 `target_vcpu`。

### 5.2 List Register（LR）溢出與 Maintenance IRQ
**GIC-400 只有 4 個硬體 LR**（相較 GICv3 通常 4–16 個），因此在多裝置或中斷併發時更容易溢出：

1. **Flush 時（`vgic_v2_flush_hwstate`）**：
   - 走訪 `irq_act_pend` TAILQ（active 優先、其次 pending 且 enabled）。
   - 將最多 `nr_lrs`（4）個 IRQ 寫入 `GICH_LR(0..3)`，並設定 `GICH_LR_EOI`（對 level-triggered IRQ 以便 deactivate 時觸發維護中斷或於 exit 時清除）。
   - **若還有剩餘尚未裝入 LR 的 enabled pending IRQ**：
     - 標記 `vgic_cpu->lr_overflow = true`。
     - 設定 `GICH_HCR |= GICH_HCR_UIE`（Underflow Interrupt Enable，當 active/pending LR 數降至 ≤ 1 時立即觸發 maintenance IRQ，exit 回 host 補填 LR）。
   - 若無溢出，清除 `GICH_HCR_UIE`。
2. **Maintenance IRQ 處理**：
   - `vgic_v2_attach()` 註冊 `GIC_PPI 9` 的 interrupt filter（`vgic_v2_maint_filter`），回傳 `FILTER_HANDLED`。
   - Guest 執行期間發生 maintenance IRQ 會直接 trap 回 EL2 → `EXCP_TYPE_MAINT_IRQ` → `vmmops_run()` 執行 `vgic_sync_hwstate()` 後立即 `continue` 重跑 `vgic_flush_hwstate()` 補填 LR，**不需離開 kernel 至 userspace bhyve**。
   - `vgic_v2_sync_hwstate()` 中若 `GICH_MISR & GICH_MISR_EOI` 置位，依 `GICH_EISR0` 清除對應 `EOICount` 並同步 level IRQ 狀態。

### 5.3 vCPU 遷移與 Context Switch
因為 `GICH_*` 是每個實體 CPU 核心（pCPU）各自獨立的硬體 bank：
- 所有 `GICH_*` 狀態的權威來源皆保存在 `hypctx->vgic_cpu->v2`（software shadow state），**不依賴留在硬體 LR 裡的內容**。
- `vgic_flush_hwstate()` 在 `intr_disable()` 後、進入 guest 前，完整重載 `GICH_HCR`、`GICH_VMCR`、`GICH_APR`、`GICH_LR(0..nr_lrs-1)`。
- `vgic_sync_hwstate()` 在退出 guest 後、`intr_restore()` 前，完整讀回並**清空已使用之 `GICH_LR(i) = 0`**，再釋放 pCPU。
- 因此，vCPU 在下一次排程遷移到不同的 pCPU 時，**天然安全**（不會把 A 核心的 LR 殘留給其他 VM，也不會遺失 B vCPU 的中斷狀態）。

### 5.4 與 `vtimer.c` 的互動
檢視 `src/sys/arm64/vmm/io/vtimer.c`：
- `get_irqid()`（line 77–86）：當 `vgic_ver == 2` 時直接回傳原始 `irqid`（`GT_VIRT_IRQ = 27`、`GT_PHYS_NS_IRQ = 30`），不帶 GICv5 flag。
- `vtimer_virtual_timer_intr()`（line 89–134）與 `callout` callback 會從非 vCPU thread 呼叫 `vgic_inject_irq()`。
- **鎖定順序（嚴格遵循 `vgic_v3` 慣例）**：
  - 永遠維持 `lr_mtx` → `irq_spinmtx`（兩者皆為 `MTX_SPIN`）。
  - 由於 `vtimer` callout 不可 sleep，任何 `vgic_v2_inject_irq()` 路徑上**禁止**使用 sleepable lock 或 `M_WAITOK`。

---

## 6. 分階段實作計畫

| 階段 | 範圍 | 交付物與驗證重點 |
| :--- | :--- | :--- |
| **Phase 1：Host `gic` 支援** | `src/sys/arm/arm/gic.{c,h}`, `src/sys/arm/arm/gic_fdt.c` | 解析 `GICH`/`GICV`/Maint IRQ，正確回報 `GIC_IVAR_VGIC` 與版本，掛載 `vgic` child device；確保既有非 vmm 開機零 regression |
| **Phase 2：Kernel `vgic_v2` 骨架與 EL2 防護** | `vgic_v2.c`, `vgic_v2_reg.h`, `vgic_internal.h`, `vmm_hyp.c`, `files.arm64`, `modules/vmm/Makefile` | `vgic_v2` 完成 probe/attach/init、`vmm_hyp.c` 加上 `ich_vmcr_el2` feature guard；`bhyve` 可成功呼叫 `VM_GET_VGIC_VERSION` 回傳 `2` |
| **Phase 3：最小單核 Guest 開機** | `vgic_v2.c` (`GICD` MMIO + `GICV` Stage-2 map + LR flush/sync), `vmm_dev.h`, `libvmmapi`, `bhyve/aarch64/fdt.c` | QEMU `-M virt,gic-version=2` 與 RPi5 實機可啟動單核 FreeBSD/Linux guest，完成 `vtimer` tick 與 UART console 輸出 |
| **Phase 4：SMP + LR Spilling + SPI** | `GICD_SGIR`、`GICD_ITARGETSR`、4-LR underflow/EOI maint IRQ、VirtIO/PCI INTx SPI | 4-vCPU guest SMP 開機正常，重負載下觸發 `GICH_HCR_UIE` 不掉中斷、不 hang |
| **Phase 5：壓力與遷移測試** | 效能與穩定性驗證 | vCPU 跨 pCPU 遷移壓力測試、多 VM 併發建立/銷毀、長期 timer/I/O 穩定性測試 |

---

## 7. 測試計畫（QEMU 與 Raspberry Pi 5 實機）

### 7.1 QEMU 驗證（`gic-version=2`）
```sh
qemu-system-aarch64 -M virt,gic-version=2,virtualization=on \
    -cpu cortex-a72 -smp 4 -m 4096M ...
```
- 確認 FreeBSD host dmesg 出現 `vgic0: <Virtual GIC v2> on gic0` 且顯示 `GICH_VTR` LR 數量。
- 確認 `kldload vmm` 成功且不發生 `ICH_VMCR_EL2` undefined instruction panic。
- 測試 1-vCPU、2-vCPU、4-vCPU guest 開機（FreeBSD 與 Linux guest）。
- 使用 `virtio-blk` + `virtio-net` 併發 I/O + `ping -f` 壓測，確認 4 個 LR 下溢出處理無遺失中斷。

### 7.2 Raspberry Pi 5 實機驗證（GIC-400）
- 確認 `bcm2712.dtsi` 映射的 `GICD=0x7fff9000`、`GICC=0x7fffa000`、`GICH=0x7fffc000`、`GICV=0x7fffe000` 與 `GIC_PPI 9` 被正確探測。
- 確認 `boot -v` 下 `GICV` 實體頁成功以 Stage-2 map 至 guest，且 guest 讀寫 `GICC_IAR`/`GICC_EOIR` 不觸發 Stage-2 data abort。
- 執行 `bhyve` 4-vCPU guest 並以 `cpuset` 強制反覆遷移 vCPU 至不同實體核心（0→1→2→3）。
- 重複啟動/銷毀 VM 20 次確認無 memory leak 與 maint IRQ refcount 問題。

---

## 8. Upstream 取捨與維護策略

| 面向 | Out-of-tree Patch（本 repo 維護） | Upstream 至 FreeBSD |
| :--- | :--- | :--- |
| 現實考量 | FreeBSD upstream（Arm Ltd）明確聚焦於 GICv3/v4 與 GICv5，新伺服器 SoC 幾乎不再使用 GICv2 | 若提交 upstream，審查週期長且可能因「硬體世代過舊」降低優先級 |
| 維護成本 | 若將實作隔離在新增的 `vgic_v2.c` / `vgic_v2_reg.h`，僅對 `gic.c`、`gic_fdt.c`、`vgic_internal.h`、`vmm_hyp.c` 做最小幅修改，rebase 成本低 | 若能被接受，長期可免除維護 `bhyve/aarch64/fdt.c` 與 `libvmmapi` 介面差異 |
| **建議策略** | **初期以本 repo 的最小侵入式 out-of-tree patch 落地**，並將 `vmm_hyp.c` 的 `ich_vmcr_el2` guard 獨立拆成小型修正先送 upstream | 待 RPi5 實機驗證穩定後，視社區意願評估是否將 `vgic_v2.c` 與 `gic.c` vGIC 探測修正提交至 FreeBSD |

---

## 9. 關鍵開放決策（Open Decisions）

1. **`GICV` 的 Stage-2 頁面大小與對齊**：FreeBSD arm64 預設 `PAGE_SIZE = 4K`（恰好匹配 `GICV` `0x2000`）；若未來啟用 16K page，必須處理 `0x7fffe000` 非 16K 對齊問題（需禁止或強制 4K Stage-2 mapping）。
2. **`arm_gic_read_ivar(GIC_IVAR_HW_REV)` 相容性**：應直接將 GICv2 的 `GIC_IVAR_HW_REV` 修正回傳 `2`（確認無現有呼叫端依賴 `GICD_IIDR_VAR`），或新增獨立的 `GIC_IVAR_ARCH_REV`？
3. **`GICD_CPENDSGIR` / `GICD_SPENDSGIR` 與 multi-target SPI**：Phase 3 可先簡化為 RAZ/WI 與 single-target `ffs(target_mask)-1`，需確認 Linux/FreeBSD guest 驅動程式在 GICv2 模式下是否完全相容。
4. **`bhyve` `pci_irq` 與無 MSI 支援**：在 GICv2 guest FDT 中移除 `msi-controller` 後，需確認 `bhyve` 的 VirtIO PCI devices 是否正確退回 legacy INTx 模式且不嘗試配置 MSI-X。
