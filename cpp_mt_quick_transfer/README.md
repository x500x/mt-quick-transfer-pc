# MT 文件快传 (Windows C++ 客户端)

使用 C++20 / MSVC 与 Windows 原生 API 编写，兼容 MT 管理器 2.26.13 文件快传（`MTQ5` / `MTT2` / `MTQD` / `_mtquick._tcp.local.` / TLS 1.2 mTLS）及本仓库 Python 双端。

## 功能

- **资源管理器右键菜单 (`MTQuickTransferShellExt.dll`)**
  - 实现 `IShellExtInit` / `IContextMenu3` / `IExplorerCommand`，支持单文件、多文件与文件夹多选传入。
  - 默认通过命名管道（`\\.\pipe\MTQuickTransfer_IPC_v1`）弹出快传浮窗，可在设置或托盘菜单切换为级联子菜单。
  - 有管理员权限时注册到 `HKLM` 并写入 `Shell Extensions\Approved`，普通权限回退到 `HKCU`。
- **局域网发现**
  - 逐物理网卡绑定 UDP 广播（过滤 `198.18.0.0/15`、WSL、VMware 等虚拟网卡），配合 ARP 邻居扫描、本地回环及被动 mDNS 监听。
  - 监听 mDNS Goodbye（`TTL=0`）并结合 TCP 探活移除离线设备。
- **本机接收**
  - 默认启动自动监听 TCP TLS 1.2、UDP `54871..54878` 与 mDNS `5353`，响应 `PTR` / `SRV` / `TXT` / `A` 查询，支持查看 `mtquick:1` 接收二维码。
  - 支持自定义保存目录（`HKCU\Software\MTQuickTransfer\SaveDir`）、同名文件处理策略（自动重命名 / 覆盖 / 跳过）、子目录大小写及非法字符清洗撞名去重，以及白名单自动接收（`%LOCALAPPDATA%\MTQuickTransfer\whitelist.tsv`）。
- **窗口与托盘**
  - Direct2D / DirectWrite 绘制，跟随系统浅色/深色主题与强调色，支持高 DPI。
  - 主窗口支持拖入文件到队列或直接拖到设备行发送；提供独立置顶悬浮拖放窗（`--drop-window`）。
  - 系统托盘左键切换主窗口显示/隐藏，右键打开菜单（不拉起后台主窗口）。
- **扫码与配对码**
  - 内置纯 C++ 二维码编解码器，支持框选屏幕扫码、摄像头扫码（Media Foundation）、剪贴板识别、本地图片识别（WIC）与文本粘贴。
  - 支持 6 位配对码自动匹配在线设备，或输入 `IP:端口` 与可选证书指纹直连。

## 编译

环境：Windows 10/11 x64、Visual Studio 2022、CMake >= 3.20、Ninja。

```bat
build.bat
```

产物位于 `build\Release\`：

- `MTQuickTransfer.exe`
- `MTQuickTransferShellExt.dll`

静态链接 CRT（`/MT`），仅依赖 Windows 系统 DLL（`Schannel` / `CNG` / `WIC` / `DWM` / `Media Foundation` / `Shell32`）。

## 命令行参数

```bat
MTQuickTransfer.exe                       :: 打开主窗口（已运行时唤醒已有实例）
MTQuickTransfer.exe --drop-window         :: 打开悬浮拖放窗
MTQuickTransfer.exe --tray                :: 最小化启动到系统托盘
MTQuickTransfer.exe --register-shell      :: 注册资源管理器右键菜单
MTQuickTransfer.exe --unregister-shell    :: 卸载资源管理器右键菜单
MTQuickTransfer.exe --send <文件/目录...>  :: 加载指定文件或文件夹发送
```
