# MT Quick Transfer — PC 互通客户端（C++ Windows 集成版 & Python 双端）

完整兼容 **Android MT 管理器「文件快传 v5」** 协议的 PC 端开源实现，包含：

- **Windows 原生 C++20 / MSVC 客户端 (`cpp_mt_quick_transfer/`)**：零第三方运行时 DLL 依赖，深度融入 Windows 10/11 文件资源管理器（右键动态快传浮窗 + 悬浮拖放窗 + 扫码/配对码 + 本机接收 + 保存目录设置 + 永久白名单管理）。
- **跨平台 Python 双端库与命令行工具 (`mt_quick_transfer/`, `mt_sender.py`, `mt_receiver.py`)**：支持 Windows / Linux / macOS 与手机 MT 管理器及 C++ 客户端双向高速互传文件、文件夹与文本。

---

## 核心特性

### 1. Windows C++20 原生客户端 (`MTQuickTransfer.exe` + `MTQuickTransferShellExt.dll`)
- **资源管理器右键实时动态接管**
  - 原生 COM Shell 扩展（`IShellExtInit` + `IContextMenu3` + `IExplorerCommand`），支持任意**单文件、多文件、多文件夹混合多选**。
  - 默认采用**程序直接动态接管模式**：右键点击「MT 文件快传」即刻在鼠标旁弹出实时快传浮窗（`QuickFlyoutWindow`），实时刷新在线设备并支持一键直发；也支持在设置/托盘菜单中切换为传统右键级联子菜单模式。
  - 自动适配管理员权限（写入 `HKLM` + `Shell Extensions\Approved`，兼容高权限 `explorer.exe`）与普通用户模式（`HKCU`）。
- **实时局域网发现 & 秒级离线剔除（绕过代理 TUN）**
  - 针对 Clash / Mihomo / 虚拟网卡（`198.18.0.0/15`、WSL、VMware）优化：逐物理网卡绑定 UDP 广播套接字 + ARP 邻居单播扫描 + 本地回环探测 + 24/7 被动 mDNS（`224.0.0.251:5353`）。
  - 实时监听 mDNS Goodbye（`TTL=0`）并结合并行 TCP-RST 存活探测，接收端关闭后毫秒级从设备列表移除，杜绝幽灵离线设备。
- **让手机 MT 管理器随时稳定发现本机**
  - 默认开机/启动自动开启本机接收（可在设置中关闭），后台监听 TCP TLSv1.2 + UDP `54871..54878` + mDNS `5353`。
  - 完整响应 Android `NsdManager` 的 `PTR` / `SRV` / `TXT` / `A` 查询，支持 RFC 6762 启动连发与每 4 秒主动多播通告、多播+单播双回包，并仅通告物理局域网 IPv4。
- **保存目录自定义 & 永久接收白名单**
  - 主窗口工具栏内置 **`⚙ 设置与白名单`**（托盘菜单与「本机接收」菜单亦可直达）：支持随时修改保存目录并热生效（无需重启接收服务）。
  - 收件确认弹窗内置 **`永久信任此设备（加入白名单，以后免确认自动接收）`** 勾选框；白名单设备发来文件/文本时静默自动接收并弹出系统托盘通知。
  - 设置窗口与在线设备右键菜单均支持随时**添加、删除选中、全部清空**白名单设备。
- **Windows 11 Fluent 界面 & 悬浮拖放快传窗**
  - 自动跟随系统浅色/深色主题、支持 Windows 11 Mica/Acrylic 质感与圆角窗口、Per-Monitor V2 高 DPI 适配。
  - 独立置顶圆角 **悬浮拖放窗（`--drop-window`）**：文件/文件夹拖入即发（可固定默认接收设备或拖入时快选）。
- **多种配对方式**
  - 内置纯 C++ ISO/IEC 18004 二维码编解码器：支持**框选屏幕扫码**、**摄像头实时扫码**（Media Foundation）、**剪贴板图片/文本**、**本地图片文件**（WIC）、**粘贴 `mtquick:1` 文本**。
  - 支持输入 **6 位安全配对码 (`XXX XXX`)** 自动匹配在线设备，或输入 **`IP:端口`** 直连。
- **零外部 DLL 依赖**
  - MSVC 静态链接 CRT (`/MT`)，完全使用 Windows 原生能力（`Schannel` TLSv1.2 mTLS、`CNG` RSA-2048、`WIC` 缩略图与图像解码、`DWM`、`Media Foundation`）。

### 2. Python 跨平台双端 (`mt_quick_transfer/`)
- 完整实现 `MTQ5` 4 通道并行文件/目录流、`MTT2` GZIP 文本传输、`MTQD` UDP 广播发现、`_mtquick._tcp.local.` mDNS 应答/探测、RSA-2048 自签名 PKCS#12 证书与 TLSv1.2 mTLS 双向认证、6 位 SAS 验证码及 `mtquick:1` 二维码编解码。
- 提供即用型命令行发送端 [`mt_sender.py`](mt_sender.py)、接收端 [`mt_receiver.py`](mt_receiver.py) 以及完整双向互通测试 [`test_interop.py`](test_interop.py)。

---

## 协议实现概览

本项目完全遵循 MT 管理器 2.26.13 文件快传 v5 线协议：

| 模块 | 协议细节 |
| --- | --- |
| 传输安全 | **TLSv1.2 强制双向认证 (mTLS)**，RSA-2048 自签名 X.509 (`CN=MT Quick Transfer`)，证书 SHA-256 64 位小写十六进制作为设备指纹 |
| 6 位安全验证码 (SAS) | `BigInteger(1, SHA256(sender_fp + ":" + receiver_fp)) mod 1_000_000`，格式化为 `XXX XXX` |
| UDP 局域网发现 | 端口 `54871..54878`，**小端字节序 (LE)**，魔数 `MTQD` (`0x4D545144`)，探测包 14 字节 |
| mDNS 服务发现 | 服务类型 `_mtquick._tcp.local.`，实例名 `MT-<fp[:20]>`，TXT 字段 `name` / `id` / `type` / `protocol=5` |
| 文件/目录传输 (`MTQ5`) | 大端 Java `DataStream` + 改进型 UTF-8 (`writeUTF`)，控制通道 + **4 条并行 TLS 数据通道**分块拉取（1 MiB / 4 MiB），支持单图缩略图（≤128px）与 mtime 保留 |
| 文本传输 (`MTT2`) | 控制通道发送 80 字符规范化预览与 UTF-16 长度，正文采用 GZIP 压缩流传输 |
| 二维码载荷 | 5 行纯文本：`mtquick:1\n<64hex_fp>\n<port>\n<ipv4_list>\n<device_name>` |

---

## 目录结构

```text
.
├── cpp_mt_quick_transfer/          # Windows C++20 / MSVC 原生客户端与资源管理器扩展
│   ├── CMakeLists.txt              # CMake + Ninja + MSVC 静态构建配置
│   ├── build.bat                   # 一键 MSVC x64 Release 编译脚本
│   ├── README.md                   # C++ 客户端详细说明
│   └── src/
│       ├── core/                   # 协议、Schannel TLS、mDNS/UDP 发现、4 通道传输、QR 编解码、IPC/设置/白名单
│       ├── app/                    # Fluent 主窗口、悬浮拖放窗、右键动态浮窗、扫码、设置与白名单弹窗
│       └── shellext/               # Windows 文件资源管理器 COM 右键菜单扩展 DLL
├── mt_quick_transfer/              # 跨平台 Python 协议核心库
│   ├── protocol.py                 # 线协议常量、UDP/QR 编解码、SAS 验证码、文本预览
│   ├── identity.py                 # RSA-2048 PKCS#12 证书与 TLSv1.2 mTLS 封装
│   ├── discovery.py                # UDP 广播、mDNS 应答/扫描、TLS 存活探测
│   ├── sender.py                   # MTQ5 4 通道发送端 & MTT2 文本发送端
│   └── receiver.py                 # MTQ5 4 通道接收端 & MTT2 文本接收端
├── mt_sender.py                    # Python 发送端 CLI
├── mt_receiver.py                  # Python 接收端 CLI
└── test_interop.py                 # 协议与双端互通自动化测试
```

---

## 快速开始

### 一、Windows C++ 原生客户端

#### 1. 环境要求
- Windows 10 / 11 (x64)
- Visual Studio 2022（C++ 桌面开发工具链）、CMake ≥ 3.20、Ninja

#### 2. 一键编译
```bat
cd cpp_mt_quick_transfer
build.bat
```
编译产物位于 `cpp_mt_quick_transfer\build\Release\`：
- `MTQuickTransfer.exe` — 主程序 / 悬浮拖放窗 / 托盘后台服务 / CLI
- `MTQuickTransferShellExt.dll` — 文件资源管理器右键菜单 COM 扩展

#### 3. 使用与集成
- 双击运行 `MTQuickTransfer.exe`：
  - 启动后默认开启**本机接收模式**，手机端打开 MT 管理器「文件快传 -> 发送」即可直接扫描发现本机。
  - 点击顶部 **`🧩 安装右键`** 注册文件资源管理器右键菜单（之后在任意文件/多文件/文件夹上右键点击「MT 文件快传」即可弹出实时快传浮窗）。
  - 点击顶部 **`⚙ 设置与白名单`** 修改默认接收保存目录、开关开机自动接收/右键动态接管，以及管理/删除永久接收白名单设备。
  - 点击顶部 **`🪟 悬浮窗`** 打开置顶圆角拖放快传窗。

更多命令行参数与开发细节请参阅 [`cpp_mt_quick_transfer/README.md`](cpp_mt_quick_transfer/README.md)。

---

### 二、Python 跨平台双端 CLI

#### 1. 安装依赖
```bash
pip install pyOpenSSL cryptography
# 可选：终端渲染二维码 & 自动生成图片缩略图
pip install qrcode Pillow
```

#### 2. 常用命令
```bash
# 扫描局域网在线的 MT 管理器 / C++ / Python 接收端
python mt_sender.py scan

# 发送多个文件与文件夹（自动扫描选择接收端）
python mt_sender.py send-files ./report.pdf ./photos_dir

# 通过 IP:端口 或二维码载荷直接发送
python mt_sender.py send-files --peer 192.168.1.100:45678 ./demo.zip
python mt_sender.py send-text --first "Hello from Python!"

# 启动 Python 接收端（支持被手机 MT 管理器与 C++ 客户端扫描发现）
python mt_receiver.py -d ./received -n "My-PC"
# 自动免确认接收
python mt_receiver.py -d ./received -y
```

#### 3. 运行内置测试
```bash
python test_interop.py
```

---

## 常见问题

- **手机 MT 管理器扫不到电脑？**
  1. 请确认电脑与手机处于同一局域网 Wi-Fi（路由器未开启 AP 隔离 / 访客网络隔离）。
  2. 确认主窗口顶部 **`📥 接收中 ● ▾`** 处于开启状态（默认启动自动开启）。
  3. 若系统开启了 Windows 防火墙且网络类型为「公用」，请放行 `MTQuickTransfer.exe` 的入站 TCP/UDP 连接。
- **使用 Clash / Mihomo 等 TUN 代理时扫描不到手机？**
  - C++ 客户端已内置绕过 `198.18.0.0/15` Fake-IP TUN 网卡逻辑，直接绑定物理 Wi-Fi/以太网卡发送广播、ARP 邻居单播及 mDNS；请确保代理配置已将局域网私有网段（`192.168.0.0/16`、`10.0.0.0/8`、`172.16.0.0/12`）设为 `DIRECT` 或排除在 TUN 路由之外。
- **Windows 11 右键菜单位置？**
  - 在文件或文件夹上右键点击「显示更多选项」（或按 `Shift + F10`）即可看到带 MT 图标的「MT 文件快传」。

---

## 免责声明

本项目仅用于局域网跨设备文件传输协议学习与合法互通使用，与 MT 管理器官方无任何隶属关系。
