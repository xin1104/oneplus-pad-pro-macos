# OPD2404 (SM8650) 开源 `PadUfsEspDxe` 移植包

本补丁将 `yzddmr6/onepluspad-2pro-macos` 的开源 `UfsEspDxe`（BSD-2-Clause-Patent）移植到 `xin1104/oneplus-pad-pro-macos` 的 `caihongPkg` 中，用标准 UFSHCI + SMMUv2（Stream ID `0x60`）替代崩溃的高通闭源 `UFSDxe.efi`。

- 不触碰 `xbl` / `abl` / 熔断位 / ColorOS 15.0.0.820
- 保持原有 12+256 GB 分区表和 `unixnu-boot` / `unixnu-root` / `unixnu-data` 不变
- 新增编译开关 **`PAD_OPEN_UFS=1`**，不影响原有 `UFSDxe.efi` 回退路径
- 启动时在屏幕直接打印每一步阶段与寄存器值（`UFS HCI` → `UFS SMMU` → `UFS link` → `UFS power` → `UFS LUN0 capacity` → `UFS GPT` → `unixnu-boot mounted!`）

## 1. 应用到你的 Fork 仓库

假设你已经在本地 clone 了 `https://github.com/xiangsu1145/oneplus-pad-pro-macos`：

```bash
cd oneplus-pad-pro-macos

# 1) 把压缩包里的 firmware/ 目录直接合并解压到仓库根目录
cp -r /路径/opd2404-ufs-esp-dxe/firmware/* firmware/

# 2) 应用 caihongPkg 接入补丁（增加 PAD_OPEN_UFS=1 开关）
git apply /路径/opd2404-ufs-esp-dxe/opd2404-open-ufs.patch

# 3) 本地提交并 push（token 不经过任何第三方）
git add -A
git commit -m "feat(uefi): port open-source UfsEspDxe (SM8650) as PadUfsEspDxe"
git push
```

## 2. 编译与纯内存安全测试

在 WSL2 的 Project Mu / `caihongPkg` 构建命令里加上：

```text
PAD_OPEN_UFS=1
```

编出 UEFI 启动镜像后，**只用内存临时启动测试**（不要刷进 `boot_a`）：

```bash
fastboot boot <新编出的uefi镜像>.img
```

如果卡在任意一行（例如 `UFS: StartLink err`、`bCurrentPowerMode` 或 `SMMU ...`），拍一张屏幕照片发回来即可继续定位。
