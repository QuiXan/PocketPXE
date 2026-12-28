# 测试记录

测试日期：2026-12-29

## 测试环境

- 构建主机：Debian forky/sid，x86_64，4 核
- 交叉 GCC：Debian 16.x（x86_64、i686、armhf、aarch64）
- musl：1.2.6-2（`vendor/musl/`）
- 其他：dpkg-deb、python3、make、qemu-user 11.1.4、官方 iPXE Linux 用户态程序

## 1. 四架构构建

```sh
make -j4 dist
```

结果：

| 目标 | 大小（字节） | ELF | 静态检查 |
| --- | ---: | --- | --- |
| x86_64 | 393360 | ELF64 x86-64 | 无 PT_INTERP、无 DT_NEEDED |
| x86 | 394524 | ELF32 Intel 80386 | 无 PT_INTERP、无 DT_NEEDED |
| armhf | 333296 | ELF32 ARM | 无 PT_INTERP、无 DT_NEEDED |
| arm64 | 418112 | ELF64 AArch64 | 无 PT_INTERP、无 DT_NEEDED |

x86_64 的 `ldd` 输出 `not a dynamic executable`。四个产物执行
`--version` 均输出 `PocketPXE 3.0.0 (dnsmasq 2.93 + minihttpd, libc musl)`。
arm64 的 LOAD 段对齐为 `0x4000`（16 KiB），适配 16 KiB 页大小的 Android。

## 2. 本机冒烟测试

```sh
sh scripts/smoke-test.sh dist/pocketpxe-linux-x86_64
```

结果：`PASS: prepare, gen-config, HTTP 200/206/404, HEAD`。

覆盖内容：

- `--prepare` 生成内置 `autoexec.ipxe`，内容与源码中的 `autoexec.ipxe` 一致；
- `--gen-config` 生成包含 `interface=lo`、`server-ip=127.0.0.1` 的配置；
- HTTP 200、Range 206（响应体正确）、404、HEAD；
- 使用回环地址和高端口，免 root。

## 3. qemu-user 跨架构运行

```sh
qemu-aarch64 dist/pocketpxe-linux-arm64 --version
qemu-arm     dist/pocketpxe-linux-armhf --version
qemu-i386    dist/pocketpxe-linux-x86 --version
```

三种非宿主架构均能输出版本，并在临时目录中以 `-i lo --no-dhcp --no-tftp --http`
执行 `--prepare`，成功创建 `boot/autoexec.ipxe`。

## 4. iPXE Linux 真实网络测试（无虚拟机）

网络：隔离 TAP 网卡 `nbtap0`，服务器地址 `10.99.0.1/24`。

```sh
sudo ip tuntap add dev nbtap0 mode tap user "$USER"
sudo ip addr add 10.99.0.1/24 dev nbtap0
sudo ip link set nbtap0 up

sudo ./dist/pocketpxe-linux-x86_64 -i nbtap0 -s 10.99.0.1 \
  -m server -r 10.99.0.100,10.99.0.150 -g 10.99.0.1 -n 10.99.0.1 \
  --no-nat --no-ip-forward --no-dns-service -p 8080 -b boot --no-download

sudo ./ipxe.linux --net tap,if=nbtap0,mac=52:54:00:12:34:57
```

`ipxe.linux` 来自 `http://boot.ipxe.org/x86_64-linux/ipxe.linux`（2.0.0+）。
服务端使用测试用 `autoexec.ipxe`，内容为输出 `POCKETPXE_AUTOEXEC_OK` 和网络参数。

观察到的关键输出：

```text
net0: 10.99.0.112/255.255.255.0 gw 10.99.0.1
Next server: 10.99.0.1
Filename: autoexec.ipxe
tftp://10.99.0.1/autoexec.ipxe... ok
POCKETPXE_AUTOEXEC_OK
platform=linux buildarch=x86_64
ip=10.99.0.112 gw=10.99.0.1 dns=10.99.0.1
```

说明：官方 Linux 版 iPXE 会发送 iPXE user-class，所以 DHCP 下发的是第二阶段
`autoexec.ipxe`；这验证了 DHCP（server 模式）→ TFTP → 脚本执行的链路。
第一阶段 BIOS/UEFI 固件加载 iPXE 二进制仍需在真实设备上最终验证。

## 5. Android arm64 测试

设备：nova 5i（GLK-AL00），Android 13，arm64-v8a，KernelSU（root）。

```sh
adb push dist/pocketpxe-linux-arm64 /data/local/tmp/pocketpxe
adb shell
su
chmod 755 /data/local/tmp/pocketpxe
/data/local/tmp/pocketpxe --version
```

结果：

- `--version` 输出 `libc musl`；`file` 识别为 `ELF executable, 64-bit LSB arm64, static, stripped`；
- 在 `/data/local/tmp/pocketpxe-test` 中 `--prepare` 成功创建 `boot/autoexec.ipxe`；
- 用 `-i lo --no-dhcp --no-tftp --http -p 18082 -B 127.0.0.1` 启动 HTTP-only，
  经 `adb forward` 从电脑请求得到 200/206/404；
- 改名为 PocketPXE 后复测了上述 `--version`、`--prepare` 和 HTTP-only 项目；
  不带参数直接运行时选择 `wlan0`、`192.168.1.22/24` 并启动 DHCP proxy、TFTP
  和 HTTP 80 的验证是在同名源文件的改名前版本上完成，改名后没有再次占用
  手机上正在测试的 67/69/80 端口。

Android 测试中发现的问题及修复：

- 现象：dnsmasq 启动时报 `[core] unknown user or group: root`，只有 HTTP 子进程继续运行。
- 原因：Android 通常没有 `/etc/passwd`；dnsmasq 只在 `__ANDROID__` 下启用 root
  回退，而 musl Linux 构建不会定义 `__ANDROID__`。
- 修复：增加编译开关 `POCKETPXE_ROOT_FALLBACK`，在 `getpwnam("root")` 失败时
  按 uid/gid 0 处理；构建脚本为 dnsmasq 定义该开关。修复后 DHCP proxy 和 TFTP
  正常启动。

## 6. 尚未覆盖

- 真实 BIOS/UEFI 机器通过本服务器第一阶段加载 iPXE（需要目标设备）；
- 真实局域网中其他客户端通过代理模式获取启动信息；
- 实际物理网络上的服务器模式地址分配、DNS 转发和 NAT 规则；
- 长期运行和并发大文件传输压力测试。
