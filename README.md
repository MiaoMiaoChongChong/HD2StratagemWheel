# HD2StratagemWheel — 绝地潜兵 2 实时战备轮盘助手

轻量级原生 C++20 打造的《绝地潜兵 2》（HELLDIVERS™ 2）战备呼叫工具：通过 **零 GPU 干扰安全 GDI 截屏（可选 DXGI）+ 实时 HUD 方向箭头识别 + 战备库双向校验**，在不读内存、不注入游戏的前提下，实现**免维护战备库**与**跑动不断流的屏幕轮盘搓球**。

- **极致轻量**：核心可执行文件仅 ~510 KB（含内置多分辨率图标），采用系统托盘 + Windows 11 自带 WebView2 现代暗色设置界面，无需 200MB Electron 运行时。
- **中英双语界面 / Bilingual UI (ZH / EN)**：默认简体中文，支持在左侧栏底部 **`中文` / `English`** 快捷开关或「轮盘与按键习惯 / Wheel & Controls」页顶部下拉框中实时切换为英文，同步更新设置面板、Direct2D 轮盘浮层（含英文换行排版与省略裁剪）、系统托盘菜单及日志提示。
- **不读内存 / 不注入进程**：纯外部透明浮层（Direct2D + `UpdateLayeredWindow`）+ 标准 Windows 硬件扫描码输入（`SendInput` `KEYEVENTF_SCANCODE`）。

---

## 界面预览

<p align="center">
  <img src="docs/images/wheel-preview.png" alt="战备轮盘预览效果" width="560" />
</p>
<p align="center"><sub>轮盘预览效果（由程序 Direct2D 浮层与本地缓存游戏原图图标直接渲染；实际在游戏内叠加于透明背景之上）</sub></p>

| 总览与实时状态 | 轮盘与操作习惯设置 |
| :---: | :---: |
| ![总览与实时状态](docs/images/settings-overview.png) | ![轮盘与操作习惯设置](docs/images/settings-wheel.png) |

| 4 自己携带 + 6 自定义孔位 | 免维护战备库与 Wiki 同步 |
| :---: | :---: |
| ![4 自己携带 + 6 自定义孔位](docs/images/settings-slots.png) | ![免维护战备库与 Wiki 同步](docs/images/settings-wiki.png) |

---

## 核心特性

### 1. 双轮盘模式自由切换
- **战局实时全识别模式（默认）**：按下战备栏呼出键（默认 `左 Ctrl`）后，实时截取左上角战备栏，自动识别**当前所有可呼叫战备**（自带战备 + 活动限时免费战备 + 地狱火/SEAF/钻机等任务战备），从上到下依次填入动态 N 扇区轮盘；冷却中或不可用（如 `就位`）条目自动过滤；扇区直接显示实时裁剪的高清游戏原图。
- **备战 4 自己携带 + 6 自定义模式**：可在设置页切换为固定 4+6 填入轮盘，支持空投舱选装界面按热键（默认 `F8`）扫描 4 槽、从最近战局一键同步 4 槽或手动配置；**6 个自定义固定孔位在任意模式下都支持绑定独立键盘/鼠标侧键一键直搓**。

### 2. 实时 HUD 箭头识别 + 战备库双向校验
- 支持 **4K HDR** 实时识别：默认采用 **安全 GDI 截屏 + 纯软件 Direct2D 浮层**（不创建 D3D11/DXGI 会话，彻底避免 AMD/Win11 HDR 显卡驱动超时闪退），并在设置页保留可选 **高速 DXGI（FP16 64KB LUT）** 备选模式与一键清理图标缓存；单帧识别平均耗时 **~2.4 ms**，分辨率与语言无关。
- 识别到的方向序列与战备库交叉校验：无歧义单箭头噪声自动纠偏，有歧义绝不误判；遇到游戏刚更新、Wiki 尚未收录的新战备时，高置信度直接 Day 0 放行上轮盘并可在设置页一键收录进本地库。

### 3. 免维护战备库（直连 `helldivers.wiki.gg`）
- 内置 124 条最新战备种子数据（含常用中文名称）。
- 原生 WinHTTP 客户端一键/启动自动直连 `https://helldivers.wiki.gg/api.php` Cargo API 增量同步最新战备与按键变更，同时完整保留中文名称与用户本地自定义战备。

### 4. 全项操作习惯自定义 & 前台进程硬保护
- **仅在 `helldivers2.exe` 前台生效**：按进程镜像名精确校验，切出桌面或浏览器按 `Ctrl` 绝不误弹轮盘、不影响正常使用电脑。
- **跑动不断流**：浮层全程不抢窗口焦点（`WS_EX_NOACTIVATE`），绝不拦截键盘移动键（`WASD` / `Shift` / `Space`）。
- **全面自定义设置**：
  - 呼出键自定义 + **长按呼出 / 点按切换**
  - 确认触发时机：**滑向目标 + 松开呼出键** / **点左键（吞点击防开枪）** / **点右键（防瞄准）** / **点中键（防开镜）** / **鼠标侧键 X1·X2** / **自定义键盘确认键**
  - 游戏内方向键映射：**方向键 `↑ ↓ ← →`（推荐）** / **`WASD`** / **自定义 4 键**，以及可调按压/间隔毫秒数
  - 轮盘死区半径、缩放比例、透明度、HUD 常显后台保鲜开关

---

## 快速上手

1. 从 [Releases](../../releases) 下载最新 `HD2StratagemWheel-v*-win64.zip` 并解压到任意英文或中文目录。
2. 双击运行 `HD2StratagemWheel.exe`（关闭窗口将最小化至右下角系统托盘，右键托盘可快速切换模式、同步战备库或退出）。
3. **推荐游戏内设置**（获得最佳边跑边搓手感）：
   - 显示模式：**无边框全屏（Borderless Fullscreen）**
   - 战备方向输入键：改为 **方向键 `↑ ↓ ← →`**（这样按住 `Ctrl` 与呼出轮盘期间 `WASD + Shift` 奔跑完全不中断）
   - 如习惯其他按键（如 `WASD` 或点按切换 `Ctrl`），直接在软件「轮盘与按键习惯」页面改成与游戏一致并保存即可。

---

## 从源码编译

### 环境要求
- Windows 10 / 11 (x64)
- Visual Studio 2022（勾选「使用 C++ 的桌面开发」与 Windows 10/11 SDK）
- Edge WebView2 Runtime（Windows 11 默认内置）

### 固定版本依赖（`build.ps1` 自动拉取）
- `Microsoft.Web.WebView2` `1.0.2903.40`（静态链接 `WebView2LoaderStatic.lib`）
- `nlohmann/json` `3.11.3`（单头文件）

### 一键构建命令
```powershell
powershell -ExecutionPolicy Bypass -File .\build.ps1 -Config Release
```
构建产物位于 `build\HD2StratagemWheel.exe`（并自动拷贝同级 `ui\` 与 `data\` 目录）。

---

## License

[MIT](LICENSE)
