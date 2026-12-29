# 专为星耀14适配的显卡驱动

基于 [`Shrewdzl/strix-point-radeon-macos`](https://github.com/Shrewdzl/strix-point-radeon-macos) `v1.1-preview` 源码，针对 **机械革命星耀 14（AMD Ryzen AI 9 H 365 / Radeon 880M，RDNA 3.5 / GFX1150）运行 macOS 26（Tahoe）** 做的深度适配与稳定性修复版本。

> [!NOTE]
> 上游开源协议与第三方声明均完整保留于 [`LICENSE`](LICENSE)、[`THIRD_PARTY_NOTICES.md`](THIRD_PARTY_NOTICES.md) 及 [`licenses/`](licenses/) 目录。本仓库不包含任何 AMD 闭源固件、Apple 二进制或个人 SMBIOS 信息。

---

## 本仓库相比上游 `v1.1-preview` 的星耀 14 专属改动

### 1. USB-C DP Alt Mode 外接屏 + 4K/16:10 + 270° 硬件竖屏旋转
- **`userspace/phxhdmi/`（新增 `phxhdmi_dp.c`）**：实现 AMD Strix Point USB-C（`usbc0` / `usbc1`）DP Alt Mode 链路训练、热插拔检测、3840×2400@60 / 3840×2160@60 ODM2 双管线合并，以及 HUBP 硬件 270° 旋转配置。
- **`kernel/PhxBringup/PhxBringup.cpp`**：
  - 将 Pipe 0 第三缓冲槽位调整至 `0x06600000` 空闲区间，为外接 3840×2400 / 2400×3840 静态窗口腾出 `0x0D500000`（`0x02B00000` 字节）显存窗口；
  - 新增 `scanoutCopyStatic` 与 DCN 3.5 ODM1/HUBPREQ2 双管线同步翻转，兼容竖屏未旋转源步长（`pitch_px < width`）。
- **`kernel/StrixAMDFB/` & `kernel/PhxAccel/`**：放行外接显示器 `0° / 90° / 180° / 270°` 旋转模式与对应 HiDPI 分辨率，解决外接屏无法在系统设置中调整旋转以及画面比例异常的问题。

### 2. 双高分屏流畅度优化（内屏 2880×1800@120Hz + 外接 4K@60Hz）
- **`kernel/PhxBringup/PhxBringup.cpp`**：将 `gBgInflightCap` 默认值改为 `0`、`gVblGateUs` 默认值改为 `0`，消除 120Hz 内屏与 60Hz 外接屏同时工作时后台应用 GPU 提交被过度节流导致的明显卡顿。

### 3. 外接屏热拔出防 `WindowServer` 死锁修复
- **`kernel/StrixAMDFB/src/StrixAMDFBExt.cpp`**：
  - 修复拔掉外接屏后 `StrixAMDFBExt::runVblLoop` 立刻停止发送垂直同步（VBL）回调、导致 `WindowServer` 主线程卡死在 `sleepGate` 40 秒超时崩溃的问题；
  - 断开外接屏后只要 `fVblSlots` 仍有等待监听者，每 `20 ms` 继续递增帧号并触发回调直至最后一帧安全排空，随后再进入 `100 ms` 低功耗休眠，并在 `WillPowerOff` 时主动唤醒线程。

### 4. GPUVM 叶子页表自动回收 + 页表/映射上限扩容（防长跑闪屏与崩溃）
- **`kernel/PhxBringup/PhxBringup.cpp`**：
  - 修复双高分屏长时间运行（如连续运行十余小时）后，因为 `vmUnmap()` 只清零 PTE 不回收空叶子页表导致 `pt_pages` 撞满原 `4096` 页硬上限、触发大量 `vm_map` 映射失败（`kIOReturnNoMemory`）进而画面闪烁并导致 `WindowServer` `abort()` 崩溃的问题；
  - 在 `PhxBringup::vmUnmap()` 中加入安全的空叶子页表回收机制（确认 512 项 PTE 全 0 后先解绑 PD0，在 `mfence` + `vmFlushTlb()` 完成后再推入空闲栈供 `vmPte()` 复用）；
  - 将 `kPtChunks` 从 `256`（4,096 页 / ~8 GiB）扩展至 `1024`（16,384 页 / ~32 GiB），并改为按需懒分配，使 `PhxBringup` 对象常驻大小反而从 `405 KiB` 降至 `15 KiB`；
  - 将单客户端 `kMaxMaps` 从 `4096` 扩展至 `8192`；
  - 在 `sysctl debug.phxalloc` 输出中新增 `pt: reclaimed=... reused=... cap=16384 max_maps=8192` 实时统计。

---

## 预编译组件清单（`prebuilt/`）

| 组件 | 路径 | 目标位置 | Mach-O UUID / SHA-256 |
| --- | --- | --- | --- |
| `PhxBringup.kext` | `prebuilt/kexts/PhxBringup.kext` | 内置硬盘 `EFI/OC/Kexts/PhxBringup.kext` | UUID: `E26D8AF5-48FC-320F-8EDA-B65D8FDCD0D4` |
| `StrixAMDFB.kext` | `prebuilt/kexts/StrixAMDFB.kext` | `/Library/Extensions/StrixAMDFB.kext` | UUID: `B631D778-CD73-3542-9760-214F53062F77` |
| `PhxAccel.kext` | `prebuilt/kexts/PhxAccel.kext` | `/Library/Extensions/PhxAccel.kext` | UUID: `F9D2BF83-0556-3A3F-9308-44E290D864D4` |
| `phxhdmi` | `prebuilt/bin/phxhdmi` | `/Users/Shared/gpu/phxctl/phxhdmi` | SHA-256: `0991b307...9d469f` |

---

## 快速安装（已装过上游 `v1.1-preview` 的星耀 14）

### 仅更新 `PhxBringup.kext`（含最新 GPU 页表回收修复）

```bash
sudo ./scripts/install_xingyao14_prebuilt.sh --only-bringup
```

### 全量安装星耀 14 全部 4 个预编译组件（自动备份旧版 + 重建 AuxKC）

```bash
sudo ./scripts/install_xingyao14_prebuilt.sh
```

安装完成后重启一次，可通过以下命令核验：

```bash
# 查看已加载的 kext UUID
kextstat | grep -iE 'PhxBringup|StrixAMDFB|PhxAccel'

# 查看 GPU 分配与页表自动回收统计（应能看到 reclaimed/reused 递增，vm_map=0）
sysctl debug.phxalloc

# 查看外接 USB-C / HDMI 状态
sudo /Users/Shared/gpu/phxctl/phxhdmi status
```

---

## 从源码重新编译

- 编译 `PhxBringup.kext`：`./kernel/PhxBringup/build.sh`
- 编译 `StrixAMDFB.kext`：`make -C kernel/StrixAMDFB`
- 编译 `PhxAccel.kext`：`./kernel/PhxAccel/build.sh`
- 编译 `phxhdmi`：`./userspace/phxhdmi/build.sh`

---

## 已知问题

- **Telegram 13.3.0（macOS 26.2 SDK 液态玻璃特效）**：在当前 `v1.1` 的 `NVMTLDriver.bundle` 下启动可能导致桌面 1 合成黑屏（鼠标与全屏桌面 2 正常，执行 `killall Telegram` 立刻恢复），待在用户态 `NVMTLDriver` 中进一步定位修复。

---

## 致谢与原始文档

- 上游项目：[Shrewdzl/strix-point-radeon-macos](https://github.com/Shrewdzl/strix-point-radeon-macos)
- 原始上游说明：[`docs/UPSTREAM_README.md`](docs/UPSTREAM_README.md) / [`docs/UPSTREAM_README_CN.md`](docs/UPSTREAM_README_CN.md)
