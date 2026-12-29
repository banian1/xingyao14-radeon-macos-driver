#!/bin/bash
set -euo pipefail

if [ "$(id -u)" -ne 0 ]; then
    echo "ERROR: 请用 sudo 运行此脚本" >&2
    exit 1
fi

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"
ONLY_BRINGUP=0
if [ "${1:-}" = "--only-bringup" ]; then
    ONLY_BRINGUP=1
fi

TS="$(date +%Y%m%d-%H%M%S)"
BACKUP_DIR="/Users/Shared/gpu_backup/xingyao14_install_${TS}"
mkdir -p "${BACKUP_DIR}"

SRC_BRINGUP="${REPO_ROOT}/prebuilt/kexts/PhxBringup.kext"
SRC_FB="${REPO_ROOT}/prebuilt/kexts/StrixAMDFB.kext"
SRC_ACCEL="${REPO_ROOT}/prebuilt/kexts/PhxAccel.kext"
SRC_HDMI="${REPO_ROOT}/prebuilt/bin/phxhdmi"

# 1. 更新内置硬盘 EFI 分区的 PhxBringup.kext
ROOT_PART="$(diskutil info / | awk -F': *' '/Device Identifier:/{print $2}')"
PHYS_STORE="$(diskutil apfs list 2>/dev/null | awk -v p="${ROOT_PART}" '
    /APFS Physical Store Disk:/ { store=$NF }
    $0 ~ ("APFS Volume Disk.*: *" p "$") || $0 ~ ("Mount Point: */$") { if (store != "") { print store; exit } }
')"
BOOT_WHOLE="${PHYS_STORE:+$(diskutil info "${PHYS_STORE}" | awk -F': *' '/Part of Whole:/{print $2}')}"
ESP_DEV="/dev/${BOOT_WHOLE:-disk0}s1"
echo "== 定位内置系统盘 EFI 分区: ${ESP_DEV} =="

ESP_MOUNT="$(diskutil info "${ESP_DEV}" 2>/dev/null | awk -F': *' '/Mount Point:/{print $2}')"
WE_MOUNTED=0
if [ -z "${ESP_MOUNT}" ]; then
    ESP_MOUNT="/tmp/esp_xy14_$$"
    mkdir -p "${ESP_MOUNT}"
    diskutil mount -mountPoint "${ESP_MOUNT}" "${ESP_DEV}"
    WE_MOUNTED=1
fi

cleanup() {
    sync
    if [ "${WE_MOUNTED}" -eq 1 ]; then
        diskutil unmount "${ESP_DEV}" >/dev/null 2>&1 || true
        rmdir "${ESP_MOUNT}" >/dev/null 2>&1 || true
    fi
}
trap cleanup EXIT

TARGET_BRINGUP="${ESP_MOUNT}/EFI/OC/Kexts/PhxBringup.kext"
if [ ! -f "${ESP_MOUNT}/EFI/OC/config.plist" ] || [ ! -d "${TARGET_BRINGUP}" ]; then
    echo "ERROR: ${ESP_DEV} 中未找到 EFI/OC/Kexts/PhxBringup.kext" >&2
    exit 1
fi

cp -Rp "${TARGET_BRINGUP}" "${BACKUP_DIR}/PhxBringup.kext"
rm -rf "${TARGET_BRINGUP}"
COPYFILE_DISABLE=1 cp -R "${SRC_BRINGUP}" "${TARGET_BRINGUP}"
find "${TARGET_BRINGUP}" \( -name '._*' -o -name '.DS_Store' \) -delete
/usr/bin/plutil -lint "${TARGET_BRINGUP}/Contents/Info.plist"
/usr/bin/plutil -lint "${ESP_MOUNT}/EFI/OC/config.plist"
echo "已更新 EFI PhxBringup.kext ($(/usr/bin/dwarfdump --uuid "${TARGET_BRINGUP}/Contents/MacOS/PhxBringup" | awk '{print $2}'))"

if [ "${ONLY_BRINGUP}" -eq 1 ]; then
    echo "完成（仅更新 PhxBringup.kext）。备份位于: ${BACKUP_DIR}。重启生效。"
    exit 0
fi

# 2. 更新 /Library/Extensions 中的 StrixAMDFB.kext 与 PhxAccel.kext 并重建 AuxKC
for name in StrixAMDFB PhxAccel; do
    src="${REPO_ROOT}/prebuilt/kexts/${name}.kext"
    dst="/Library/Extensions/${name}.kext"
    if [ -d "${dst}" ]; then
        cp -Rp "${dst}" "${BACKUP_DIR}/${name}.kext"
    fi
    rm -rf "${dst}"
    cp -Rp "${src}" "${dst}"
    chown -R root:wheel "${dst}"
    chmod -R 755 "${dst}"
done

echo "== 重建 AuxiliaryKernelExtensions.kc =="
/usr/bin/kmutil create -n aux \
    --boot-path /System/Library/KernelCollections/BootKernelExtensions.kc \
    --system-path /System/Library/KernelCollections/SystemKernelExtensions.kc \
    --auxiliary-path /Library/KernelCollections/AuxiliaryKernelExtensions.kc \
    --allow-missing-kdk -z

# 3. 更新 phxhdmi 工具
if [ -f /Users/Shared/gpu/phxctl/phxhdmi ]; then
    cp -p /Users/Shared/gpu/phxctl/phxhdmi "${BACKUP_DIR}/phxhdmi"
fi
mkdir -p /Users/Shared/gpu/phxctl
cp -f "${SRC_HDMI}" /Users/Shared/gpu/phxctl/phxhdmi
chown root:wheel /Users/Shared/gpu/phxctl/phxhdmi
chmod 755 /Users/Shared/gpu/phxctl/phxhdmi

echo "============================================================"
echo "星耀 14 显卡驱动全部组件安装完成！备份位置: ${BACKUP_DIR}"
echo "请重启电脑使所有内核驱动生效。"
echo "============================================================"
