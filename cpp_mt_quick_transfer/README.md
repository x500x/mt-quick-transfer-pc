# MT 文件快传 (C++ MSVC Windows 资源管理器集成版)

基于 **C++20 / MSVC** 与 **纯 Windows 原生 API（零第三方 DLL 依赖）** 编写，完整兼容 **MT 管理器 2.26.13 文件快传 (MTQ5 / MTT2 / MTQD / mDNS / TLSv1.2 mTLS)** 以及同目录 Python 双端。

## 核心功能

1. **Windows 文件资源管理器右键菜单集成 (`MTQuickTransferShellExt.dll`)**
   - 原生 COM Shell 扩展（`IShellExtInit` + `IContextMenu3` + `IExplorerCommand`），支持 **多文件 + 多文件夹混合多选**，一次调用全部传入。
   - 右键自动展示「**MT 文件快传 ▶**」级联子菜单，实时通过 Named Pipe (`\\.\pipe\MTQuickTransfer_IPC_v1`) 读取局域网在线的 MT 管理器 / Python 接收端及 6 位配对码，直接点击目标设备即可发送，也可在子菜单中选择扫码发送或输入配对码 / IP 发送。
   - **免管理员权限**：全部注册在当前用户 `HKCU\Software\Classes` 下，支持主界面一键安装/卸载，或命令行注册。
2. **Windows 11 Fluent 界面 & 独立悬浮拖放快传窗**
   - 自动跟随 Windows 浅色/深色主题、支持 Windows 11 Mica/Acrylic 质感与圆角窗口、Per-Monitor V2 高 DPI 适配。
   - **主窗口拖放区**：可直接拖入多个文件与文件夹，或直接拖到某个在线设备卡片上立即发送。
   - **悬浮拖放快传窗 (`--drop-window`)**：小巧置顶圆角窗口，拖入文件/文件夹即刻发送给默认目标设备（未固定默认目标时在鼠标处弹出在线设备快选菜单）。
3. **多方式扫码 (`qr_codec`)**
   - 内置纯 C++ ISO/IEC 18004 二维码解码器与编码器（支持 Reed-Solomon 纠错、透视校正、旋转/倾斜、不均匀光照与反色二维码）。
   - 支持 **框选屏幕二维码**、**摄像头实时扫码 (Media Foundation)**、**剪贴板图片/文本**、**本地图片文件 (WIC)**、**手动粘贴 `mtquick:1` 文本**。
4. **6 位配对码 & IP:端口直连**
   - 支持输入 6 位安全配对码 (`XXX XXX` / `XXXXXX`) 自动匹配局域网在线设备，或直接输入 `IP:端口`（及可选 64 位 SHA-256 指纹）连接。
   - 发送和接收确认弹窗均实时显示与 MT 管理器完全一致的 6 位 SAS 安全验证码。
5. **局域网实时扫描 & 本机接收模式**
   - 同时支持 UDP 广播探测 (`54871..54878` 小端 `MTQD`)、mDNS (`_mtquick._tcp.local.`) 与 TLSv1.2 双向证书探测。
   - 主窗口可一键开启 **本机接收模式** 并生成标准 `mtquick:1` 二维码，供手机 MT 管理器反向扫码发送文件到电脑。
   - 关闭窗口默认最小化至系统托盘，保持后台局域网发现与 Named Pipe 缓存常驻，保证资源管理器右键菜单毫秒级弹出。

## 编译方式 (MSVC x64)

运行：

```bat
build.bat
```

编译产物位于 `build\Release\`：
- `MTQuickTransfer.exe`（主程序 + 悬浮拖放窗 + 托盘守护进程 + CLI）
- `MTQuickTransferShellExt.dll`（Windows 文件资源管理器右键菜单 COM 扩展）

两者均静态链接 CRT (`/MT`)，仅依赖 Windows 系统自带 DLL（`Schannel` / `CNG` / `WIC` / `DWM` / `Media Foundation` / `Shell32`），可直接复制到任意 Windows 10/11 x64 电脑运行。

## 常用命令行参数

```bat
MTQuickTransfer.exe                     :: 打开主窗口（单实例唤醒）
MTQuickTransfer.exe --drop-window       :: 打开悬浮置顶拖放快传窗
MTQuickTransfer.exe --tray              :: 静默启动到系统托盘（保持右键在线设备列表实时更新）
MTQuickTransfer.exe --register-shell    :: 注册资源管理器右键菜单（HKCU，免管理员）
MTQuickTransfer.exe --unregister-shell  :: 卸载资源管理器右键菜单
MTQuickTransfer.exe --send <文件/目录...> :: 直接加载指定文件/文件夹发送
```
