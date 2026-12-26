# mt-quick-transfer-pc

兼容 Android MT 管理器「文件快传 v5」协议的 PC 端实现，包含 Windows 原生 C++ 客户端与跨平台 Python 命令行工具。

## 目录结构

```text
.
├── cpp_mt_quick_transfer/    Windows C++20 客户端与资源管理器右键扩展
│   ├── CMakeLists.txt
│   ├── build.bat
│   ├── README.md
│   └── src/
│       ├── core/             协议、Schannel TLS、UDP/mDNS 发现、4 通道传输、QR 编解码、IPC
│       ├── app/              主窗口、悬浮拖放窗、右键快传浮窗、扫码、设置与白名单
│       └── shellext/         资源管理器右键菜单 COM DLL
├── mt_quick_transfer/        Python 协议库
│   ├── protocol.py           线协议编解码、UDP/QR 格式、6 位配对码
│   ├── identity.py           RSA-2048 PKCS#12 证书与 TLS 1.2 mTLS
│   ├── discovery.py          UDP 广播、mDNS 应答/探测、TLS 探测
│   ├── sender.py             MTQ5 文件发送端与 MTT2 文本发送端
│   └── receiver.py           MTQ5 文件接收端与 MTT2 文本接收端
├── mt_sender.py              Python 发送端命令行
├── mt_receiver.py            Python 接收端命令行
└── test_interop.py           协议与双端互通测试
```

## 主要功能

### Windows 客户端 (`cpp_mt_quick_transfer/`)

- **资源管理器右键菜单**：通过 COM Shell 扩展（`MTQuickTransferShellExt.dll`）支持单文件、多文件与文件夹混合多选发送；默认弹出鼠标旁快传浮窗，可在设置中切换为级联子菜单。
- **局域网发现**：同时使用多网卡 UDP 广播、ARP 邻居探测、本地回环与 mDNS（`_mtquick._tcp.local.`），过滤 `198.18.0.0/15` 等代理 TUN 及虚拟网卡；支持 mDNS Goodbye 与 TCP 探活，离线设备会及时从列表移除。
- **本机接收**：启动后默认监听 TCP TLS 1.2、UDP `54871..54878` 与 mDNS `5353`，手机端 MT 管理器可直接扫描发现，也可通过本机二维码连接。
- **接收设置**：支持自定义保存目录、同名文件处理策略（自动重命名 / 覆盖 / 跳过）、子目录大小写/非法字符撞名自动去重、白名单设备自动接收，以及开机自启动和系统托盘驻留。
- **扫码与手动连接**：内置纯 C++ 二维码编解码，支持框选屏幕扫码、摄像头扫码、剪贴板识别、图片文件识别、粘贴 `mtquick:1` 文本，以及 6 位配对码或 `IP:端口` 直连。
- **悬浮拖放窗**：可独立置顶显示，拖入文件或文件夹即可发送。
- **无第三方运行时依赖**：MSVC 静态链接 CRT（`/MT`），TLS、证书、图像解码、摄像头与界面均调用 Windows 系统 API。

### Python 命令行工具

- 完整实现 `MTQ5` 4 通道并行文件/目录传输、`MTT2` GZIP 文本传输、`MTQD` UDP 发现、mDNS 发现、TLS 1.2 mTLS 与同名文件策略。
- 可与 Android MT 管理器及上述 Windows C++ 客户端双向互通。

## 协议说明

基于 MT 管理器 2.26.13 文件快传 v5 协议实现：

| 项目 | 说明 |
| --- | --- |
| 传输层安全 | TLS 1.2 双向认证（mTLS），RSA-2048 自签名证书（`CN=MT Quick Transfer`），证书 SHA-256（64 位小写 hex）作为设备指纹 |
| 6 位配对码 | `BigInteger(1, SHA256(sender_fp + ":" + receiver_fp)) mod 1_000_000`，格式 `XXX XXX` |
| UDP 发现 | 端口 `54871..54878`，小端字节序，魔数 `MTQD`（`0x4D545144`），探测包 14 字节 |
| mDNS 发现 | `_mtquick._tcp.local.`，实例名 `MT-<fp[:20]>`，TXT 包含 `name` / `id` / `type` / `protocol=5` |
| 文件传输 (`MTQ5`) | 大端 Java `DataStream` + Modified UTF-8，控制通道 + 4 条并行 TLS 数据通道分块拉取（1 MiB / 4 MiB），保留 mtime，单图附带缩略图（≤128px） |
| 文本传输 (`MTT2`) | 控制通道发送 80 字符预览与 UTF-16 长度，正文以 GZIP 压缩流传输 |
| 二维码格式 | 5 行文本：`mtquick:1\n<64hex_fp>\n<port>\n<ipv4_list>\n<device_name>` |

## 编译与使用

### Windows C++ 客户端

环境要求：Windows 10/11 x64、Visual Studio 2022（C++ 桌面工具链）、CMake >= 3.20、Ninja。

```bat
cd cpp_mt_quick_transfer
build.bat
```

构建产物位于 `cpp_mt_quick_transfer\build\Release\`：

- `MTQuickTransfer.exe`
- `MTQuickTransferShellExt.dll`

运行 `MTQuickTransfer.exe` 后，点击工具栏「安装右键」即可注册资源管理器右键菜单；点击「设置」可修改保存目录、同名文件处理方式与白名单。更多参数见 [`cpp_mt_quick_transfer/README.md`](cpp_mt_quick_transfer/README.md)。

### Python 命令行

安装依赖：

```bash
pip install pyOpenSSL cryptography
# 可选：终端二维码与图片缩略图
pip install qrcode Pillow
```

常用命令：

```bash
# 扫描局域网接收端
python mt_sender.py scan

# 发送文件或文件夹
python mt_sender.py send-files ./report.pdf ./photos_dir

# 指定 IP:端口 或直接发送文本
python mt_sender.py send-files --peer 192.168.1.100:45678 ./demo.zip
python mt_sender.py send-text --first "hello"

# 启动接收端（可选 --conflict rename|overwrite|skip、-y 自动接收）
python mt_receiver.py -d ./received -n "My-PC"
```

运行测试：

```bash
python test_interop.py
```

## 常见问题

- **手机扫不到电脑**：确认手机与电脑在同一局域网且路由器未开启 AP 隔离；确认程序处于「接收中」状态，并在 Windows 防火墙中允许 `MTQuickTransfer.exe` 的入站 TCP/UDP。
- **开启代理 TUN 时扫不到设备**：客户端已过滤 `198.18.0.0/15` 等虚拟网卡；如仍受影响，请在代理规则中将局域网私有网段（`192.168.0.0/16`、`10.0.0.0/8`、`172.16.0.0/12`）设为直连。
- **Windows 11 右键菜单位置**：右键文件或文件夹后点击「显示更多选项」（或按 `Shift+F10`）即可看到「MT 文件快传」。

## 说明

本项目仅用于局域网设备间文件传输互通，与 MT 管理器官方无隶属关系。
