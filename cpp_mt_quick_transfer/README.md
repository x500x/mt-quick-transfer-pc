# MT 文件快传 (C++20 MSVC Windows 资源管理器集成版)

基于 **C++20 / MSVC** 与 **纯 Windows 原生 API（零第三方运行时 DLL 依赖）** 编写，完整兼容 **MT 管理器 2.26.13 文件快传（`MTQ5` / `MTT2` / `MTQD` / `_mtquick._tcp.local.` mDNS / TLSv1.2 mTLS）** 以及仓库内的 Python 双端实现。

## 核心功能

1. **Windows 文件资源管理器右键菜单 & 实时动态接管 (`MTQuickTransferShellExt.dll`)**
   - 原生 COM Shell 扩展（`IShellExtInit` + `IContextMenu3` + `IExplorerCommand`），支持 **多文件 + 多文件夹混合多选**，一次右键全部传入。
   - **程序直接动态接管模式（默认开启）**：右键点击「MT 文件快传」直接通过 Named Pipe (`\\.\pipe\MTQuickTransfer_IPC_v1`) 唤起鼠标旁实时快传浮窗（`QuickFlyoutWindow`），实时展示在线设备并在设备下线时秒级移除；也可在设置或托盘菜单切换为经典级联子菜单模式。
   - 自动优先写入 `HKLM\Software\Classes\AllFilesystemObjects` + `Shell Extensions\Approved`（兼容高权限 `explorer.exe`），普通用户自动回退到 `HKCU`。
2. **绕过 VPN/虚拟网卡的实时局域网发现 & 秒级离线剔除**
   - 逐物理网卡绑定 UDP 套接字（跳过 Clash/Mihomo `198.18.0.0/15` TUN、WSL、VMware），叠加 ARP 邻居单播扫描、本地回环探测与 24/7 被动 mDNS 监听。
   - 实时处理 mDNS Goodbye（`TTL=0`）并结合并行 TCP-RST 存活探测，关闭接收端后约 0.2s 内即可自动从在线列表移除。
3. **本机自动接收（支持被手机 MT 管理器直接扫描）**
   - 启动默认开启本机接收（可在设置中关闭并持久化），监听 TCP TLSv1.2、UDP `54871..54878` 与 mDNS `5353`。
   - 完整响应 Android `NsdManager` 的 `PTR` / `SRV` / `TXT` / `A` 查询，支持启动连发与 4 秒周期主动多播通告、多播+单播双回包，并仅通告物理局域网 IPv4。
   - 支持一键查看标准 `mtquick:1` 本机接收二维码。
4. **保存目录设置 & 永久接收白名单**
   - 顶部 **`⚙ 设置与白名单`** 按钮（以及托盘菜单、「本机接收」下拉菜单）打开统一设置窗口：
     - **保存目录**：调用现代文件夹选择器修改，持久化至 `HKCU\Software\MTQuickTransfer\SaveDir` 并实时热更新生效。
     - **永久白名单**：持久化至 `%LOCALAPPDATA%\MTQuickTransfer\whitelist.tsv`；来件确认弹窗支持勾选「永久信任此设备（加入白名单，以后免确认自动接收）」，后续该设备发送的文件/文本自动接收并弹出系统托盘通知；设置窗口支持从在线设备添加、删除选中（含 `Delete` 键）与清空全部，主窗口设备卡片右键亦可一键增删白名单。
5. **Windows 11 Fluent 界面 & 独立悬浮拖放快传窗**
   - 自动跟随 Windows 浅色/深色主题、支持 Windows 11 Mica/Acrylic 质感与圆角窗口、Per-Monitor V2 高 DPI 适配。
   - **主窗口拖放区**：可拖入多文件/文件夹到队列，也可直接拖到某个在线设备卡片上立即发送。
   - **悬浮拖放快传窗 (`--drop-window`)**：小巧置顶圆角窗口，拖入文件/文件夹即刻发送给默认目标设备（未固定默认目标时在鼠标处弹出在线设备快选菜单）。
6. **多方式扫码 & 6 位配对码 / IP 直连**
   - 内置纯 C++ ISO/IEC 18004 二维码编解码器（支持 Reed-Solomon 纠错、透视校正、旋转/倾斜、不均匀光照与反色二维码）。
   - 支持 **框选屏幕二维码**、**摄像头实时扫码 (Media Foundation)**、**剪贴板图片/文本**、**本地图片文件 (WIC)**、**手动粘贴 `mtquick:1` 文本**。
   - 支持输入 **6 位安全配对码 (`XXX XXX` / `XXXXXX`)** 自动匹配在线设备，或输入 **`IP:端口`**（及可选 64 位 SHA-256 指纹）直连。

## 编译方式 (MSVC x64)

运行：

```bat
build.bat
```

脚本使用 `CMake + Ninja + MSVC cl.exe`（自动设置 UTF-8 编译与中文 `/showIncludes` 头文件依赖追踪、RC `/c65001` 资源编码）。编译产物位于 `build\Release\`：
- `MTQuickTransfer.exe`（主程序 + 悬浮拖放窗 + 右键动态浮窗 + 托盘守护进程 + CLI）
- `MTQuickTransferShellExt.dll`（Windows 文件资源管理器右键菜单 COM 扩展）

两者均静态链接 CRT (`/MT`)，仅依赖 Windows 系统自带 DLL（`Schannel` / `CNG` / `WIC` / `DWM` / `Media Foundation` / `Shell32`），可直接复制到任意 Windows 10/11 x64 电脑运行。

## 常用命令行参数

```bat
MTQuickTransfer.exe                       :: 打开主窗口（单实例唤醒）
MTQuickTransfer.exe --drop-window         :: 打开悬浮置顶拖放快传窗
MTQuickTransfer.exe --tray                :: 静默启动到系统托盘（后台接收 + 实时发现常驻）
MTQuickTransfer.exe --register-shell      :: 注册资源管理器右键菜单
MTQuickTransfer.exe --unregister-shell    :: 卸载资源管理器右键菜单
MTQuickTransfer.exe --send <文件/目录...>  :: 直接加载指定文件/文件夹发送
```
