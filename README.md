# Huawei MatePad 11 2021 · DBY-W09 Recovery UEFI · R47

面向骁龙 865（SM8250 / kona）、8 GiB 内存版的实验性移植，基于 Project Silicium。通过 recovery 分区进入 UEFI，从 TF 卡选择 ARM64 EFI 程序。

**实机进度：UEFI 已能读取 TF 卡，Windows 11 ARM64 仍停在转圈画面，尚未进入桌面。** PE 和直接部署到 NTFS 的系统都出现过这一现象。当前代码用于开发和诊断。

## 启动与操作

1. 设备需已解锁并允许写 recovery。先保存本机原始 recovery 和可用的恢复途径。固件包含清理 misc 启动请求的逻辑。
2. TF 卡使用 FAT32 EFI 系统分区。将 ARM64 启动文件放在 `\EFI\BOOT\BOOTAA64.EFI`。Windows 还需要指向实际系统分区的 BCD 和匹配的系统文件。
3. 进入 recovery，确认菜单显示 R47。音量键移动，电源键打开卷、目录或 EFI 文件。选择上级目录可返回。外接键盘 F2 打开日志，音量键翻页，电源键返回。

## R31 到 R47 的主要改动

- [启动菜单](Platforms/Huawei/dby_w09Pkg/Applications/DbyBootSelector/)增加 GOP 大字界面、路径浏览、按键操作和分页诊断。
- [SD 策略](Platforms/Huawei/dby_w09Pkg/Drivers/DbySdPolicyDxe/)针对 SDCC2（0x08804000）调整控制器能力，保留 PIO 传输。
- [内存表](Platforms/Huawei/dby_w09Pkg/Library/MemoryMapLib/MemoryMapLib.c)按 8 GiB 机型调整高地址内存范围。请勿直接用于其他容量。
- [DSDT](Silicium-ACPI/Platforms/Huawei/dby_w09/DSDT.dsl)向 Windows 描述 SDC2。UEFI 成功读卡只能证明固件阶段可用。
- [Mu_Basecore 补丁](Resources/MuPatches/DbyW09-Trace.patch)记录大块读卡、内存分配和 ExitBootServices。构建脚本按设备应用。部分诊断行保留早期版本标签，识别固件以菜单 BUILD 为准。

## 构建与刷写

请先按 [构建说明](Building.md) 配置 Linux 工具链、Mono 和 Python 环境。使用独立工作目录，构建脚本会修改子模块工作树。

```bash
git clone --recurse-submodules https://github.com/xiewenbin219-dev/uefi-dby_w09.git
cd uefi-dby_w09
python3 -m pip install -r pip-requirements.txt
DISABLE_DEBUG_MACRO_CHECK=TRUE python3 build_uefi.py -d dby_w09 -r DEBUG
```

本机 recovery 打包使用已验证能启动的 DBY-W09 参考镜像，通过 unpack_bootimg 保留头参数和 ramdisk，用 gzip -n 压缩 Build/dby_w09Pkg/dby_w09-kernel 后以 mkbootimg 替换 kernel。输出超过参考大小时停止，较小时补零到参考大小。参考镜像需自行准备。通用构建产物不能直接当作已验证的 recovery 包。

仅在已生成对应 recovery 镜像并确认分区名后执行，文件路径按实际位置调整。

```bash
fastboot flash recovery ./recovery-dby_w09-uefi-tf-r47-sd-windows-boot.img
fastboot reboot
```

## Windows 启动排查

此前日志出现过 ExitBootServices 成功返回。直装系统的 BCD 曾误留 WinPEMode，已在测试卡上关闭并开启 bootlog 和 SOS，效果待实机确认。此项修改位于卡上的 BCD，刷固件不会更新它。

下一步核对 SDCC2 中断映射（当前写入 204，候选值 236 尚未验证）、时钟、电源和 Windows 启动阶段的存储驱动。转圈本身不能判定根因。反馈时请附菜单 BUILD、启动路径、持续时间及最后一屏照片。如有 Windows/ntbtlog.txt 和 Windows/Panther 日志，请一并提供。

## 上游项目说明

# Project Silicium UEFI for ARM64-Based Devices

[![Documentation](https://img.shields.io/badge/docs-unixnu.com-2A5BD7?logo=readthedocs&logoColor=white)](https://unixnu.com)

UniXNU device documentation: [unixnu.com](https://unixnu.com).

<!-- ![Banner](https://github.com/Project-Silicium/Mu-Silicium/blob/main/Resources/Pictures/Banner.png) -->

## Description

This Project focuses on Making ARM-Based Devices Boot Operating Systems like Windows or Linux using Custom UEFI Firmware.

## Resources

- [Status](Status.md)
- [Building](Building.md)
- [Guides](https://github.com/Project-Silicium/Guides/blob/main/README.md)
- [Discord Server](https://discord.gg/Dx2QgMx7Sv)

## Frequently asked Questions

### **Is my Device Supported in this Project?**
- To Check if your Device is Supported, Take a Look at the Status Page Referenced in the Section Above.

### **What do I do if my Device isn't Supported in this Project?**
- We made some Guides that Explain How to Port your Device that are Referenced in the Section Above.

## Credits

[Microsoft](https://github.com/microsoft/) for their [Project Mu](https://microsoft.github.io/mu/) which Powers this Project. <br>
[WOA-Project](https://github.com/WOA-Project/) for their [mu_andromeda_platforms](https://github.com/WOA-Project/mu_andromeda_platforms/) which is used as Base for this Project. <br>
[Project Aloha](https://github.com/Project-Aloha/) for their [mu_aloha_platforms](https://github.com/Project-Aloha/mu_aloha_platforms/) which is used as Reference for some SoCs. <br>
[Open Surface RT](https://openrt.gitbook.io/open-surfacert/) for their Help on Tegra Related Stuff.

[sonic011gamer](https://github.com/sonic011gamer/) and [halal-beef](https://github.com/halal-beef/) for their Amazing Work on Exynos Related Stuff.

## License

All code except drivers in `GPLDrivers` & `GPLApplications` & `GPLLibrary` directories are licensed under BSD-2-Clause. <br />
GPL Drivers are licensed under `GPLv2` or later license.
