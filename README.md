# netbootd

一个**用 musl 链接的、完全静态的单文件 PXE/iPXE 启动服务器**。它把
[dnsmasq](https://thekelleys.org.uk/dnsmasq/doc.html) 2.93 的 DHCP / TFTP /
DNS 引擎、minihttpd 静态 HTTP 服务和一个小启动器融合进同一个可执行文件。
启动器负责探测网卡和地址、生成启动目录、下载 iPXE 引导文件、写入内置
`autoexec.ipxe`，并按配置启动 DHCP、TFTP、HTTP 和 DNS。

本项目以 `netbootd_arm64` 参考实现为基础，主要变化：

- 链接 **musl libc**，不链接 glibc，也不需要 Android 的 bionic；
- 同一份源码可生成 **x86_64 / x86 (i686) / armhf (ARMv7 hard-float) / arm64**
  四个 Linux 静态目标，每个约 326–409 KiB；
- 使用 GitHub Actions 做四架构自动编译并上传 artifact（暂时不创建 Release）；
- 二进制报告 `libc musl`，构建脚本会检查没有 `PT_INTERP` 和 `DT_NEEDED`。

## 特性

- **DHCP**：代理模式（只补充 PXE/iPXE 启动信息）和服务器模式（分配地址）。
- **TFTP**：提供 iPXE 引导文件、`autoexec.ipxe` 和用户镜像。
- **HTTP**：GET/HEAD、HTTP Keep-Alive、单段 Range（206/416），使用
  `sendfile()` 发送大 ISO。
- **DNS**：服务器模式下可选内置 DNS 转发，默认自动探测上游 DNS。
- **NAT/转发**：服务器模式下可选自动配置 IPv4 转发和 iptables NAT，退出时恢复。
- **Android**：静态 Linux 二进制可直接放到 Android 的 `/data/local/tmp`，
  root 下运行（绑定 67/69/80 和操作网络接口需要 root）。

## 下载与构建产物

GitHub Actions 每次构建会生成以下 artifact：

| 目标 | 产物 | 典型用途 |
| --- | --- | --- |
| x86_64 | `netbootd-linux-x86_64` | 普通 64 位 Linux 主机、服务器 |
| x86 | `netbootd-linux-x86` | 32 位 x86 Linux |
| armhf | `netbootd-linux-armhf` | ARMv7 硬浮点 Linux、部分 ARM 设备 |
| arm64 | `netbootd-linux-arm64` | 64 位 ARM Linux、多数现代 Android 手机 |

这些文件都是 ELF 静态可执行文件，不依赖目标机器上的 libc 或动态加载器。
工作流只上传 artifact，不创建 GitHub Release。

## 源码结构

```text
netbootd/
├── netbootd.c                 # 启动器、配置、网络探测、下载器、NAT/DNS 逻辑
├── minihttpd.c                # HTTP 服务
├── dnsmasq/                   # dnsmasq 2.93 源码（含其许可证）
├── autoexec.ipxe              # 内置默认 iPXE 菜单（构建时嵌入）
├── dnsmasq.config             # dnsmasq 编译功能开关
├── scripts/
│   ├── build.sh               # 单个目标的 musl 构建
│   ├── dnsmasq-flags.sh       # 把 dnsmasq.config 转成 COPTS
│   ├── embed_autoexec.py      # 把 autoexec.ipxe 嵌入为默认菜单
│   └── smoke-test.sh          # 免 root 的本机冒烟测试
├── vendor/musl/               # Debian musl 1.2.6-2 包（仅用于构建时取 musl）
├── Makefile
├── netbootd.conf.example
└── .github/workflows/build.yml
```

`dnsmasq/` 是构建时编译进二进制的源码，不是运行时依赖。

## 快速开始

### Linux

```sh
# 以 root 运行，才能绑定 DHCP 67 / TFTP 69 / HTTP 80 并操作网络接口
sudo ./dist/netbootd-linux-x86_64

# 也可以指定网卡、启动目录和 HTTP 端口
sudo ./dist/netbootd-linux-x86_64 -i eth0 -b boot-file -p 8080
```

程序默认前台运行，日志打印到终端；Ctrl-C 停止。建议在一个固定目录运行：

```sh
mkdir -p /opt/netbootd && cd /opt/netbootd
sudo /path/to/netbootd-linux-x86_64
```

### Android

把对应架构的二进制推到手机：

```sh
adb push dist/netbootd-linux-arm64 /data/local/tmp/netbootd
adb shell
su
chmod 755 /data/local/tmp/netbootd
mkdir -p /data/local/ipxe
cd /data/local/ipxe
/data/local/tmp/netbootd
```

Android 侧只需要把二进制文件放到可执行目录并以 root 运行。具体地：

- 二进制是纯静态 musl ELF，**不依赖 glibc 或 Android bionic**；
- 绑定 67/69/80 等特权端口需要 root；
- 部分 Android 系统没有可用的 `/etc/resolv.conf`，程序内置了 DNS 探测和
  `boot.ipxe.org` 的 IP 回退；
- 部分设备 SELinux/内核策略会限制 iptables 或转发，相关功能失败时只打印警告，
  DHCP/TFTP/HTTP 仍继续运行。
- Android 通常没有 `/etc/passwd`。musl 构建会定义 `NETBOOTD_ROOT_FALLBACK`，
  让 dnsmasq 在 `getpwnam("root")` 失败时按 uid/gid 0 处理，避免 DHCP/TFTP
  因 `unknown user or group: root` 启动失败。

## 首次运行的自动动作

1. 创建启用服务对应的目录和 `os/` 子目录（默认 `boot-file/`、`boot-file/os/`）。
2. 缺少 iPXE 引导文件时从 `http://boot.ipxe.org` 下载：
   - `ipxe-i386-pcbios.kpxe` ← `/i386-pcbios/undionly.kpxe`
   - `ipxe-i386.efi` ← `/i386-efi/ipxe.efi`
   - `ipxe-x86_64.efi` ← `/x86_64-efi/ipxe.efi`
3. 已存在且非空时不重复下载。
4. 缺少 `autoexec.ipxe` 时写入二进制内置的默认菜单；已存在时不覆盖。
5. 按开关启动 HTTP、DHCP、TFTP 和（服务器模式下的）DNS。

修改源码根目录的 `autoexec.ipxe` 后重新构建，就会更新二进制内置的默认菜单。
运行时已经存在的 `autoexec.ipxe` 不会被覆盖。

## 配置文件

默认读取当前目录的 `netbootd.conf`（不存在就忽略），也可以用 `-c FILE` 指定。
命令行参数覆盖配置文件。配置示例见 [`netbootd.conf.example`](netbootd.conf.example)。

| 配置键 | 命令行 | 默认 | 说明 |
| --- | --- | --- | --- |
| `interface` | `-i` | `auto` | 网卡名；`auto` 优先默认路由网卡，否则第一个可用 IPv4 网卡 |
| `server-ip` | `-s` | `auto` | 服务器 IP；默认取所选网卡地址 |
| `dhcp` | `--dhcp` / `--no-dhcp` | `yes` | DHCP 开关 |
| `tftp` | `--tftp` / `--no-tftp` | `yes` | TFTP 开关 |
| `http` | `--http` / `--no-http` | `yes` | HTTP 开关 |
| `dhcp-mode` | `-m` | `proxy` | `proxy` 或 `server` |
| `dhcp-range` | `-r` | `auto` | 服务器模式地址池；`auto` 或 `START,END` |
| `lease-time` | `-l` | `12h` | 服务器模式租期 |
| `gateway` | `-g` | `auto` | DHCP 下发网关 |
| `dns` | `-n` | `auto` | DHCP 下发 DNS |
| `dns-service` | `--dns-service MODE` | `auto` | 内置 DNS：`auto` / `yes` / `no` |
| `dns-upstream` | `--dns-upstream LIST` | `auto` | 内置 DNS 上游；`auto` 或 `IP[,IP...]` |
| `ip-forward` | `--ip-forward` / `--no-ip-forward` | `yes` | 服务器模式按需开启 IPv4 转发并在退出时恢复 |
| `nat` | `--nat` / `--no-nat` | `yes` | 服务器模式添加/清理 NAT 和 FORWARD 规则 |
| `nat-interface` | `--nat-interface IFACE` | `auto` | NAT 出口网卡 |
| `http-port` | `-p` | `80` | HTTP 端口 |
| `http-bind` | `-B` | `auto` | HTTP 监听地址，默认服务器 IP；`0.0.0.0` 表示所有网卡 |
| `boot-dir` | `-b` | `boot-file` | 默认启动目录 |
| `tftp-root` | `--tftp-root` | 空 | TFTP 独立根目录；空表示使用 `boot-dir` |
| `http-root` | `--http-root` | 空 | HTTP 独立根目录；空表示使用 `boot-dir` |
| `download` | `--no-download` | `yes` | 是否自动下载缺少的 iPXE 文件 |
| `ipxe-base-url` | `--ipxe-base-url` | `http://boot.ipxe.org` | iPXE 下载源 |
| `ipxe-boot-url` | `--ipxe-boot-url` | 空 | iPXE 第二阶段的 bootfile URL；默认用 TFTP `autoexec.ipxe` |
| `lease-file` | `--lease-file` | `netbootd.leases` | DHCP 租约文件 |
| `pid-file` | `--pid-file` | `netbootd.pid` | dnsmasq PID 文件 |
| `log-file` | `--log-file` | `netbootd.log` | 仅 `--daemon` 使用的日志文件 |
| `daemon` | `-D` | `no` | 后台运行 |
| `quiet` | `-q` | `no` | 不打印 HTTP 逐请求日志 |

其他命令行选项：

- `--prepare`：完成探测、创建目录、下载、写 autoexec，打印配置后退出。
- `--check`：在 `--prepare` 基础上调用 dnsmasq 的 `--test` 检查生成的配置。
- `--gen-config [FILE]`：探测默认网卡/IP/网关并生成配置；省略 FILE 写
  `./netbootd.conf`，`-` 输出到标准输出。目标文件存在时拒绝覆盖。
- `-c FILE`：指定配置文件。
- `-h` / `-v`：帮助 / 版本。

所有缓存目录和运行文件（租约、PID、日志）相对于**运行时当前目录**解析，
不是相对于配置文件所在目录。

## 服务开关组合

- 默认：DHCP + TFTP + HTTP。
- `--no-dhcp --no-tftp`：只运行 HTTP。
- `--no-http`：只运行 DHCP 和 TFTP。
- `--no-dhcp`：运行 TFTP 和 HTTP，不启动 DHCP。
- `--no-tftp`：DHCP 和 HTTP 仍运行，但没有 TFTP 服务。
- 三者全部关闭：报错退出。

## DHCP 的两种模式

### 代理模式（默认）

```sh
sudo ./netbootd -i eth0
```

- 地址仍由原来的路由器分配；本程序只对 PXE/iPXE 客户端补充启动信息。
- 普通 DHCP 客户端不会收到本程序的响应。
- 需要与 PXE 客户机在同一个二层广播域；AP 隔离、访客网络或 VLAN 会挡住广播。
- UEFI PXE 在代理模式下还会访问 UDP 4011，抓包时不要只抓 67/68。

### 服务器模式

```sh
sudo ./netbootd -m server -i eth0
sudo ./netbootd -m server -i eth0 -r 192.168.3.100,192.168.3.200
```

- 生成 `dhcp-range=START,END,NETMASK,LEASE`，下发网关和 DNS。
- 默认关闭 dnsmasq 的 ICMP 地址占用预检（`--no-ping`），避免虚拟/桥接网络
  中整个地址池被误判占用。
- `auto` 地址池自动避开本机 IP 和网关；更大的子网会尝试把地址池放到相邻
  `/24` 中。
- 同一广播域内不要再运行第二个 DHCP 服务器（包括路由器自带的 DHCP）。

### DNS、转发和 NAT

这些逻辑只在 DHCP 服务器模式下生效。

- `dns-service=auto`：当 DHCP 下发的 DNS 指向本机且 53 端口空闲时启用 DNS。
- `dns-upstream=auto`：系统 DNS → 系统网关 → `8.8.8.8`，也可显式指定。
- `ip-forward=yes`：如果 `/proc/sys/net/ipv4/ip_forward` 原本为 0，启动时设为 1，
  退出时恢复；原本为 1 时不修改。
- `nat=yes`：添加并维护 `POSTROUTING MASQUERADE` 和 `FORWARD` 规则，退出时只
  删除本程序添加的规则。找不到 `iptables` 或出口网卡时只警告，不阻止启动。
- 进程被 `SIGKILL` 杀死时无法执行清理；正常退出、Ctrl-C 和 SIGTERM 会清理。

## 启动文件与目录

默认布局：

```text
<当前目录>/
├── netbootd.conf          # 可选
├── netbootd.leases        # 运行后生成
├── netbootd.pid           # 运行后生成
├── netbootd.log           # 仅 --daemon
└── boot-file/             # 默认 HTTP/TFTP 根
    ├── autoexec.ipxe      # 内置默认菜单，已存在不覆盖
    ├── ipxe-i386-pcbios.kpxe
    ├── ipxe-i386.efi
    ├── ipxe-x86_64.efi
    └── os/                # 放系统镜像/内核/initrd
```

- `tftp-root` / `http-root` 为空时使用 `boot-dir`。
- 自动生成的 iPXE 文件和 `autoexec.ipxe` 放在：TFTP 开启时的 `tftp-root`；
  否则 HTTP 开启时的 `http-root`；否则 `boot-dir`。
- DHCP 会按客户端架构下发第一阶段 bootfile；检测到 iPXE user-class 后改为
  下发 `autoexec.ipxe`（或 `ipxe-boot-url`）。
- iPXE 阶段通过 HTTP 启动 ISO 时，路径相对于 HTTP 根目录，例如
  `sanboot http://192.168.3.198/os/win.iso`。

## HTTP / TFTP / 下载器

- HTTP 仅提供静态文件，无 HTTPS、CGI、认证和目录列表；支持 Range 和 HEAD。
- TFTP 只读，支持 `blksize`、`tsize` 选项和大文件。
- 自动下载优先使用 `curl`、`wget`、`busybox wget`、`toybox wget`、`fetch`、
  `python3` 等外部命令；都不可用时使用内置 HTTP 下载器。
- 内置下载器支持 `http://`；有外部 `curl`/`wget` 时也可以使用 `https://`。
- 下载先写 `*.part`，确认非空且不是 HTML 后原子重命名。
- 网络不可用不会阻止 DHCP/TFTP/HTTP 启动；可以手动把引导文件放进启动目录。

## 构建

### 本地构建依赖

以 Debian/Ubuntu 为例（x86_64 主机交叉编译其余三种架构）：

```sh
sudo apt-get update
sudo apt-get install -y \
  gcc-x86-64-linux-gnu gcc-i686-linux-gnu \
  gcc-arm-linux-gnueabihf gcc-aarch64-linux-gnu \
  linux-libc-dev-amd64-cross linux-libc-dev-i386-cross \
  linux-libc-dev-armhf-cross linux-libc-dev-arm64-cross \
  make python3 dpkg-deb file binutils

# 生成四个目标到 dist/
make -j4 dist

# 只构建其中一个
make TARGETS=arm64 dist
```

构建脚本不会链接宿主机的 glibc 头文件、启动文件或 `libc.so`。它从
`vendor/musl/` 中的 Debian 包提取对应架构的 musl 头文件、`crt*.o` 和
`libc.a`，使用交叉 GCC 编译，再用 `-nostdlib -static` 和 musl 的启动文件链接：

```text
musl headers + libc.a  ──►  编译/链接  ──►  静态 ELF（无 PT_INTERP / DT_NEEDED）
```

编译完成后脚本会用 `readelf` 检查静态性。arm64 目标使用 16 KiB 最大页对齐，
可运行在启用 16 KiB 页大小的新 Android 设备上。

常用环境变量：

```sh
JOBS=4 make dist
OUT=/tmp/netbootd-arm64 make TARGETS=arm64 dist
BUILD_ROOT=/tmp/nbd-build make dist
MUSL_PACKAGE_DIR=/path/to/musl-debs make dist
```

### GitHub Actions

`.github/workflows/build.yml` 在 push、pull request 和手动触发时：

1. 安装交叉 GCC 和对应的 Linux UAPI 头文件；
2. 分别构建 x86_64、x86、armhf、arm64；
3. 校验产物；x86_64 额外运行免 root 的冒烟测试；
4. 用 `actions/upload-artifact` 上传四个二进制。

**工作流不会创建 GitHub Release**。

## 测试

免 root、只使用回环接口的冒烟测试：

```sh
make check
# 等价于：make TARGETS=x86_64 dist && sh scripts/smoke-test.sh dist/netbootd-linux-x86_64
```

它检查 `--prepare`、`--gen-config`、内置 `autoexec.ipxe`、HTTP 200、Range 206、
HEAD 和 404。

使用官方 iPXE Linux 用户态程序（`http://boot.ipxe.org/x86_64-linux/ipxe.linux`）
可以在不安装虚拟机的情况下测试 DHCP → TFTP → `autoexec.ipxe` 链路：

```sh
# 需要 root、ip 命令和 libslirp0；创建一个隔离的 TAP 网卡
sudo ip tuntap add dev nbtap0 mode tap user "$USER"
sudo ip addr add 10.99.0.1/24 dev nbtap0
sudo ip link set nbtap0 up

# 以服务器模式运行 netbootd（示例）
sudo ./dist/netbootd-linux-x86_64 -i nbtap0 -s 10.99.0.1 \
  -m server -r 10.99.0.100,10.99.0.150 -g 10.99.0.1 -n 10.99.0.1 \
  --no-nat --no-ip-forward --no-dns-service -p 8080 -b boot --no-download

# 另一个终端：让 iPXE 把 nbtap0 当作网卡启动
sudo ./ipxe.linux --net tap,if=nbtap0,mac=52:54:00:12:34:56
```

官方 Linux 版 iPXE 会以 iPXE user-class 发起 DHCP，因此适合验证第二阶段
`autoexec.ipxe` 的 TFTP/HTTP 加载；真实 BIOS/UEFI 机器的第一阶段 iPXE
加载仍建议在目标设备上最终验证。

## 已有验证记录

- 四个目标均用 musl 1.2.6-2 构建成功；`x86_64` 385 KB、`x86` 386 KB、
  `armhf` 326 KB、`arm64` 409 KB。
- 四个产物均无 `PT_INTERP`、无 `DT_NEEDED`，`--version` 报告 `libc musl`，
  `ldd` 报告 `not a dynamic executable`。
- 使用本仓库构建的 x86_64 产物在隔离 TAP 上完成了官方 iPXE Linux 的
  DHCP → TFTP → `autoexec.ipxe` 启动测试。
- HTTP 200、206 Range、404、HEAD 已验证。
- 其他架构产物可在 `qemu-user` 下运行 `--version`/`--prepare`（见
  [`docs/TESTING.md`](docs/TESTING.md)）。
- Android 13、arm64-v8a（nova 5i，KernelSU root）上已实际运行 arm64 产物，
  验证了 `--version`、`--prepare`、HTTP-only 模式，以及默认配置下
  `wlan0` + DHCP proxy + TFTP + HTTP 80 的服务启动。

## 排查

- **必须 root**：绑定 67/69/80 和操作网卡需要 root。非 root 可以只开高 HTTP 端口
  （`--no-dhcp --no-tftp -p 8080`）。
- **收不到 PXE 请求**：先确认客户端、服务器在同一广播域；用
  `tcpdump -i <iface> -n -e -vv 'udp and (port 67 or 68 or 69 or 4011)'` 抓包。
- **两个 DHCP 服务器**：使用服务器模式时关闭路由器 DHCP。
- **80 端口被占用**：改用 `-p 8080`，并同步修改菜单中的 HTTP URL；PXE 的
  DHCP/TFTP 部分不依赖 HTTP 服务。
- **代理模式无响应**：AP 隔离、访客网络、VLAN、不同 SSID 都会阻挡广播。
- **iPXE 拿不到 `autoexec.ipxe`**：确认 TFTP 69 可达，或设置
  `--ipxe-boot-url http://<server>:<port>/autoexec.ipxe` 改走 HTTP。
- **DHCPDISCOVER no address available**：清理旧的租约文件或换一个
  `--lease-file`；确认 `--no-ping` 生效。
- **Android 无 DNS**：优先把 iPXE 文件手动放进启动目录；内置下载器对
  `boot.ipxe.org` 有 IP 回退。
- **日志文件**：仅 `--daemon` 时写 `--log-file`；前台运行时日志在终端。

## 许可与致谢

- 本项目整体以 **GPL-2.0-or-later** 发布，见 [`LICENSE`](LICENSE)。
- [dnsmasq](https://thekelleys.org.uk/dnsmasq/doc.html) 2.93 是 Simon Kelley
  等人的作品，采用 GPLv2/GPLv3；源码和原始许可证保留在 `dnsmasq/` 中。
- `minihttpd` 和启动器来自 `netbootd_arm64` 参考实现，本项目对其做了
  musl 多架构构建、命名和测试脚本方面的调整。
- musl libc 采用 MIT 许可证；`vendor/musl/` 中的 Debian 包仅用于提取
  musl 头文件、启动文件和静态库。
