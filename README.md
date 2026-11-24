# LIT SoC

**开机选 `LIT SoC`，QEMU 把安装器直接画到物理显示器；装完再从同一菜单进系统。**

LIT SoC 不是跑在 Fedora 桌面里的一个进程。GRUB 加载宿主内核和一块
自带 QEMU 运行时的 initramfs，在系统 pivot 进 Fedora 之前直接启动
QEMU；宿主内核只提供硬件和总线，Fedora 用户态完全不参与。

## 一条龙

### 1. 把 ISO 放进 `img/`

```sh
mkdir -p img
cp ~/Downloads/ubuntu-26.04.1-desktop-amd64.iso img/
# 或者从你选的镜像站下载：
curl -L -o img/ubuntu-26.04.1-desktop-amd64.iso '<ubuntu-mirror-url>'
```

`img/` 里放一个 `*.iso` 即可；initramfs 取文件名排序后的第一个。
要换系统或版本，直接换这个 ISO，不用改 GRUB。

系统盘固定叫 `img/litdisk.qcow2`，虚拟大小 **512 GiB**；如果不存在，
第一次选安装时会自动创建。

### 2. 构建

```sh
./sw/build.sh                     # LIT 原创层
./vm/qemu-x86/build.sh            # LIT QEMU + qemu-img
./vm/baremetal/initramfs/build.sh # 宿主 kernel 用的直启 initramfs
```

QEMU 依赖（Fedora）：

```sh
sudo dnf install virglrenderer-devel libepoxy-devel \
    pulseaudio-libs-devel libslirp-devel SDL2-devel
```

### 3. 装 GRUB 菜单

```sh
sudo ./vm/baremetal/install-grub.sh
```

脚本备份 `/boot/grub2/grub.cfg`，生成一个默认外观的二级菜单：

```text
LIT SoC
├─ Install from ISO in img/
└─ Boot installed disk
```

Fedora 仍是默认启动项；要进 LIT 就在 GRUB 里选 `LIT SoC`。

### 4. 重启，装，再启动

选 **Install from ISO in img/**：QEMU 从 `img/*.iso` 启动安装器，画面在
物理显示器上，键盘鼠标走宿主 DRM/input。装完重启，选
**Boot installed disk**：QEMU 从 `img/litdisk.qcow2` 启动。

这就是全部操作：放 ISO、构建、装菜单、重启。没有 VNC，没有 Fedora
桌面，没有额外的虚拟机管理程序。

## 它是什么

```text
LIT SoC
└─ n 个 LIT vCPU（产品默认 4，硅目标 128）
   └─ 32 个计算簇 / vCPU
      └─ 32 个 64 位寄存器槽 / 簇
```

- **广播只在 vCPU 内**：32 个计算簇共享一个 PC、一条指令流；vCPU 之间
  各有 PC，不广播。
- **V/F 图住在寄存器文件里**：`r[0]=V`、`r[1]=src`、`r[2]=gain`、
  `r[3]=weight`，每周期全局提交全部簇，加权 Hamming 得到距离。
- **原创层不碰商品 ISA**：`src/lit_original.c` 只管共享 PC、组停机、
  V/F 图和提交；x86-64 指令交给 QEMU。
- **商品层是 QEMU**：`LITX86CPU` 是 `X86CPU` 的 QOM 子类，隐藏 32 个
  完整簇状态，TCG 把一个 TB 广播到所有簇。Linux 模式用
  `group-exec=off`，标量 Linux 代码只跑 leader。

## 一台机器的数字

| 项 | 直启配置 |
|---|---|
| LIT vCPU | **12** |
| 计算簇 | **384**（12 × 32） |
| 64 位寄存器槽 | **12,288**（384 × 32） |
| 寄存器文件 | **96 KiB** |
| guest RAM | **26,633 MiB**（宿主 27,657 MiB − 1 GiB） |
| 系统盘 | **512 GiB** `litdisk.qcow2` |
| 显示 | **SDL/KMSDRM 物理屏**，无 VNC |
| 安装镜像 | `img/` 里任意 `*.iso` |

## 直启链

```text
GRUB 'LIT SoC'
  └─ host vmlinuz + lit-initramfs
       └─ QEMU runtime + .so + pc-bios + SDL/KMSDRM
            └─ -cpu lit 的 LIT SoC
                 ├─ 12 vCPU × 32 簇
                 ├─ img/litdisk.qcow2（512 GiB）
                 └─ img/*.iso（安装器，可替换）
```

- **QEMU 运行时寄生在宿主内核上**：initramfs 的 `pre-pivot` hook 在
  pivot 进 Fedora 前 `exec` QEMU；宿主内核供 syscall、DRM/KMS、input、
  网络，Fedora root 只读挂载来取 `img/`。
- **物理显示**：`-display sdl,gl=off`，SDL/KMSDRM 直接占
  `/dev/dri/card0`，安装器就在机器自己的屏幕上。
- **满内存**：guest RAM = 宿主 `MemTotal` − 1 GiB（本机 26633 MiB）。
- **大硬盘**：`litdisk.qcow2` 512 GiB；空白盘自动建，装完即用。
- **不写死系统**：GRUB 只传 `lit.mode=install|disk`，ISO 和磁盘由
  initramfs 在 `img/` 里搜索。

## 目录

```text
include/             原创层接口
src/                 共享 PC、组停机、V/F 图、提交、Hamming
sw/                  liblit.a / liblit.so 构建
vm/qemu-x86/         LIT QEMU 胶水、单补丁、构建
vm/baremetal/        GRUB 二级菜单、initramfs、安装器
docs/                中/英架构说明
memory/              因果记忆
img/                 litdisk.qcow2 + *.iso（本地，gitignored）
build/               外部 QEMU 源码/构建（本地，gitignored）
```

## 常用命令

```sh
./sw/build.sh
./sw/clean.sh
./vm/qemu-x86/build.sh
./vm/baremetal/initramfs/build.sh
sudo ./vm/baremetal/install-grub.sh
```

架构细节见 [`docs/cn/x86-soc.md`](docs/cn/x86-soc.md)；
因果记录见 [`memory/`](memory/)。
