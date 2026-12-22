# 安装指南

> [English](../en/install.md) | 中文

返回 [README.zh.md](../../README.zh.md)。

> [!WARNING]
> **正在积极开发中**：`edk2-sunxi` 与 `windows-sunxi` 均处于持续开发阶段。操作板载存储前请务必备份重要数据，并确保具备 USB FEL 救砖条件。

## 准备工作

1. **UEFI 固件**：从 [edk2-sunxi Releases (`dev`)](https://github.com/BigfootACA/edk2-sunxi/releases/tag/dev) 下载对应开发板的固件包（或自行从源码构建）。
2. **驱动包**：从 [windows-sunxi Releases (`dev`)](https://github.com/BigfootACA/windows-sunxi/releases/tag/dev) 下载 `windows-sunxi-arm64-drivers-<YY.MM.DD.NN>.7z` 并解压（内含 `drivers/`、`tools/`、`ClassFunRootCA.cer`、`sunxi-test-signing.cer`、`LICENSE` 与 `licenses/`）。
3. **Windows on ARM64 镜像**：官方 Windows 11 on ARM64 ISO 或 WIM（`install.wim` / `install.esd`）。
4. **主机部署工具**：
   - **Linux 主机（推荐）**：**[Droid-VM/wintool](https://github.com/Droid-VM/wintool)** —— 面向 Linux 的原生 Windows 镜像部署与离线维护工具，支持直接写入系统镜像、生成引导、注入驱动、导入签名证书与开启测试签名。
   - **Windows 主机**：系统自带 `diskpart`、`DISM`、`bcdboot`、`bcdedit`（在线更新可使用 `pnputil`）。

---

## 方式一：线刷（USB FEL + EDK II 大容量存储模式）

适合直接将 Windows 安装到板载 UFS 或 eMMC 存储中。

### 1. 使用 USB FEL 刷入 `edk2-sunxi` 到设备

将设备进入 USB FEL 模式，并通过 FEL 将 `edk2-sunxi` 引导或刷入目标启动介质。

具体的 FEL 引导命令、各介质偏移与固件刷写步骤请直接参考 **[edk2-sunxi 安装指南](https://github.com/BigfootACA/edk2-sunxi/blob/main/docs/zh/install.md)**，此处不再重复展开。

### 2. 启动设备并进入 EDK II Mass Storage 模式

1. 重启或上电使设备进入 `edk2-sunxi` UEFI。
2. 使用数据线将设备的 USB OTG 口连接到主机。
3. 在 UEFI 中进入 **USB Storage Device** 模式（开机阶段按热键 `m`、在 UEFI 启动菜单中选择 **USB Storage Device**，或在 UEFI Shell 中运行 `UsbStorageDeviceApp`），将板载存储（UFS / eMMC / SD）映射为主机上的 USB 磁盘。

### 3. 在主机创建分区并安装 Windows 与驱动

待主机识别出目标块设备后：

1. **创建 GPT 分区表**，务必在磁盘开头保留 **`0 – 16 MiB`** 的固件预留区（首个分区从 **16 MiB / 第 32768 扇区** 及以后开始），避免覆盖 `BOOT0`、`boot_package.fex` 及可选 OP-TEE 存储区：
   - **EFI 系统分区（ESP）**：FAT32（建议 260 MiB – 512 MiB）
   - **Windows 系统分区**：NTFS（剩余空间）
2. **部署 Windows 系统并安装 `windows-sunxi` 驱动**：
   - **Linux 主机（推荐）**：使用 **[Droid-VM/wintool](https://github.com/Droid-VM/wintool)** 将 Windows ARM64 镜像部署到目标分区，同时配置 UEFI 引导、注入解压后的 `drivers/` 驱动、导入根证书 `ClassFunRootCA.cer` 与驱动签名证书 `sunxi-test-signing.cer` 并开启测试签名（`testsigning on`）。
   - **Windows 主机**：依次使用 `dism /Apply-Image` 释放镜像、`bcdboot` 生成 UEFI 引导、`bcdedit /store <ESP>:\EFI\Microsoft\Boot\BCD /set {default} testsigning on` 开启测试签名、`dism /Image:<系统盘>:\ /Add-Driver /Driver:<解压目录>\drivers /Recurse /ForceUnsigned` 离线注入驱动，并将 `ClassFunRootCA.cer` 导入本机**受信任的根证书颁发机构**（`Root`）、`sunxi-test-signing.cer` 导入**受信任的发布者**（`TrustedPublisher`）。
3. 在主机安全弹出 USB 磁盘，退出 UEFI 的 `USB Storage Device` 界面并重启，即可进入 Windows。

---

## 方式二：离线制作镜像

适合制作 microSD 启动卡、可移动存储，或在主机上先生成可复用的完整 `.img` 磁盘镜像。

### 1. 创建分区表

创建目标大小的原始镜像文件（或直接操作 microSD 卡/块设备），写入 **GPT** 分区表：

- **注意预留固件区**：第一个分区必须从 **>= 16 MiB**（512 字节扇区号 `32768` 及以后）开始，确保全志固件槽位（`BOOT0` 与 `boot_package.fex`，位于 `0 – 15.5 MiB` 内）与任何分区互不重叠。
- 规划分区：
  - **分区 1（ESP）**：EFI 系统分区（`FAT32`，建议 260 MiB – 512 MiB）
  - **分区 2（Windows）**：Microsoft 基本数据分区（`NTFS`，剩余空间）

### 2. 写入 `edk2-sunxi` 到目标磁盘 / 镜像

将对应板型的 `edk2-sunxi` 固件（`BOOT0` 与 `boot_package.fex`）按介质偏移写入目标磁盘或镜像开头的预留槽位（不会破坏 GPT 头与分区数据）。

各介质（`sd`、`emmc`、`ufs`、`spinor`）的具体偏移与 `flash.sh` 写入命令请参考 **[edk2-sunxi 安装指南](https://github.com/BigfootACA/edk2-sunxi/blob/main/docs/zh/install.md)**。

### 3. 格式化各个分区并安装 Windows 与驱动

1. 将 ESP 分区格式化为 **FAT32**，将 Windows 分区格式化为 **NTFS**（若操作的是 `.img` 文件，Linux 下可先用 `losetup -Pf` 挂载分区设备）。
2. 部署 Windows 系统并注入 `windows-sunxi` 驱动：
   - **Linux 主机（推荐）**：使用 **[Droid-VM/wintool](https://github.com/Droid-VM/wintool)** 部署 Windows ARM64 镜像、生成 UEFI 引导并开启 `testsigning on`、导入 `ClassFunRootCA.cer`（根证书）与 `sunxi-test-signing.cer`，并注入解压后的全部 `drivers/`。
   - **Windows 主机**：挂载分区后使用 `dism` 释放镜像、`bcdboot` 创建引导、`bcdedit` 开启测试签名并用 `dism /Add-Driver /Recurse /ForceUnsigned` 注入驱动，并确保 `ClassFunRootCA.cer` 已导入 `LocalMachine\Root`、`sunxi-test-signing.cer` 已导入 `LocalMachine\TrustedPublisher`。
3. 同步缓存并卸载镜像/安全弹出存储卡；若构建的是 `.img` 文件，将其写入目标存储介质后即可上电启动。

---

## 已运行系统上的在线驱动更新

系统已正常启动（且已开启 `testsigning on`，并将 `ClassFunRootCA.cer` 导入本机**受信任的根证书颁发机构**、`sunxi-test-signing.cer` 导入**受信任的发布者**）后，可在管理员终端中导入证书并在线更新驱动：

```powershell
certutil -addstore -f Root <解压目录>\ClassFunRootCA.cer
certutil -addstore -f TrustedPublisher <解压目录>\sunxi-test-signing.cer
pnputil /add-driver <解压目录>\drivers\*.inf /subdirs /install
```
