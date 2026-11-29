# WGPU 多端零拷贝呈现方案

本文档回答两件事：**怎么让所有平台的 WGPU 呈现路径都做到"零拷贝"**，以及**这件事是否需要
patch wgpu-native 的源码**。

核对基准：提交 `b14accf1`（2026-11-28）上的源码；Linux 侧头文件核查环境为 Arch WSL，
GTK 4.24.2 / wgpu-native（`3rdparty/wgpu/webgpu.h`）。

---

## 0. 摘要

1. **不需要 patch wgpu-native。** 本方案只依赖 `webgpu.h` 已经公开的 6 种原生 surface
   （Win32 HWND / Xlib / XCB / Wayland / MetalLayer / AndroidNativeWindow），
   而其中 3 种我们已经写好了适配器。
2. **真正的缺口只有一个：GTK4。** Windows、GTK3（X11 与 Wayland）、macOS(Cocoa) 都已经在
   "零回读"这一档上；GTK4/Wayland 与 GTK4/X11 的 native overlay 首版均已接通、待 compositor
   验收；overlay 不可用或被强制关闭时仍走 `presentOffscreen()` → 回读 → GSK 采样。
3. **"完全零拷贝"（连 CPU→GPU 上传都省掉）做不到**，因为核心是软件光栅化器，帧天生在
   CPU 内存里。可达到的上限是"每帧一次上传 + GPU 内绘制 + 合成器零拷贝"。
4. 工作量集中在 GTK4 的两个 host 适配器（Wayland 子 surface / X11 子窗口）+ 一套统一的
   几何与生命周期抽象，约 2 周；其余平台是核对与可选的少量优化。

---

## 1. 口径：把"零拷贝"分成三级

| 级别 | 每帧数据流 | 端到端拷贝次数 | 谁在这一档 |
|---|---|---|---|
| **L0** | GPU 渲染 → 回读 CPU → 再上传成纹理 → 采样上屏 | 3~4 次 + 一次同步等待 | GTK4/X11 回退、GTK4 Wayland 回退 |
| **L1** | CPU→GPU 1 次上传 → GPU 内滤镜/绘制 → 合成器直接呈现 | 1 次（核心帧上传） | Windows、GTK3 X11/Wayland、GTK4 Wayland/X11（首版待验收）、macOS |
| **L2** | 核心帧本身就在显存里，全程无 CPU 参与 | 0 | 无人（需核心有 GPU 渲染后端） |

L2 在当前架构下不可达：DeSmuME 的 2D 合成器与软件光栅化器都在 CPU，唯一的 GPU 渲染器
（OpenGL 路径）也是把结果传到窗口而不是留在显存里供后续链路复用。除非核心出现真正的
GPU 后端，否则"零拷贝"的准确含义就是 **L1**。

因此本文的目标写作：**所有平台达到 L1，并保证 L1 里那唯一一次上传的量级可控。**

### 1.1 L1 的每帧账（以 Windows 为样本）

| 步骤 | 位置 | 性质 |
|---|---|---|
| ① 核心帧 BGR555 → `video.buffer` RGBA8（含背光、HUD 合成） | `windows/display.cpp:879-905` | CPU→CPU 全帧拷贝 |
| ② `wgpuQueueWriteTexture` → `videoTex`（BGRA8Unorm） | `shared/wgpu_present.cpp:2230` | CPU→GPU（内部还有一次 staging buffer 拷贝） |
| ③ render pass 画进 `wgpuSurfaceGetCurrentTexture` 的 swapchain 图像 | `shared/wgpu_present.cpp:2180` | GPU 内绘制 |
| ④ `wgpuSurfacePresent` 交给 DWM | `shared/wgpu_present.cpp:2614` | **零拷贝**（DXGI flip） |

①是核心数据格式决定的（帧在 CPU 里、且是 16bpp 555），②是"必须把像素交给 GPU"的代价，
③④才是呈现。**L1 的关键特征是"没有 ③ 之后再把像素搬回 CPU"。**

### 1.2 L0 的账（GTK4 offscreen 回退路径）

```
核心帧(BGRA, CPU) → writeTexture → videoTex → 滤镜链 → offscreenTex
   → CopyTextureToBuffer → MapAsync + wgpuDevicePoll(wait=true) → memcpy 解 padding
   → GdkMemoryTexture → GSK 上传成 GPU 纹理 → 采样到窗口
```

对应代码：

- `gtk4/emulation.cpp:511-514` 建离屏目标，`:2943` 每帧 `presentOffscreen()`；
- `shared/wgpu_present.cpp:2548-2610` 是那段 `MapAsync` + 忙等 + 逐行 `memcpy`；
- `gtk4/display.cpp` 把结果包成 `GdkMemoryTexture`，由 GSK 采样（GPU 滤镜激活时强制 LINEAR）。

这条路仍是 GTK4/X11 overlay 不可用、强制 offscreen 或 Wayland overlay 失败时的回退路径。
Wayland 的默认路径已在 P2 首版改为 native subsurface；X11 默认路径由 P3 native child window
承载；成功时均不经过这里的 readback。

---

## 2. 现状盘点

### 2.1 已经达到 L1 的路径

| 前端 | 适配器 | 呈现目标 | 证据 |
|---|---|---|---|
| Windows | `Win32PresentWindow` | `WGPUSurfaceSourceWindowsHWND` | `windows/wgpu_present_win32.cpp:49-59`；`windows/wgpu_display.cpp:754` |
| GTK3 / X11 | `LinuxX11PresentWindow` | `WGPUSurfaceSourceXlibWindow`，直接是 drawing area 的 XID | `posix/shared/wgpu_present_linux.cpp:71-81`；`posix/gtk/main.cpp:2723-2725` |
| GTK3 / Wayland | `LinuxWaylandPresentWindow` | 自建 `wl_surface` + `wl_subsurface`（desync） | `posix/shared/wgpu_present_linux.cpp:207-249`；`posix/gtk/main.cpp:2739-2741` |
| macOS / Cocoa | 无（自建 Metal 呈现，不经 wgpu） | `MacMetalDisplayView` 直接上屏 | `cocoa/userinterface/MacMetalDisplayView.mm`；`ClientVideoOutput.cpp:203` |

注意 Wayland 那条的注释（`wgpu_present_linux.cpp:94-98`），它把"为什么必须另起一个子 surface"
写清楚了：GDK 每帧都会 commit 自己的 `wl_surface`，wgpu 若抢同一个 surface，compositor 会报
协议错误。这条经验可以直接搬到 GTK4。

macOS 侧的结论需要更正一个常见误解：Cocoa 前端**已经有**原生 Metal 呈现（`CocoaDisplayView.mm:580`
实例化 `MacMetalDisplayView`，配套 `MacMetalOSD*` + `MacMetalVideoCapture`），已经是 L1；
`libwgpu_native.dylib` 虽然被嵌进 Xcode 工程，但源码里没有任何 `WGPUPresentWindow` 适配器，
即 wgpu 呈现尚未接上、也没有必要接（除非目标是把 GPU 滤镜统一到 wgpu，那是功能问题而非拷贝问题）。

### 2.2 缺口：GTK4

GTK4 没有子窗口，`GdkSurface` 是整个 toplevel 的唯一 surface，且由 GSK 全权绘制。于是：

- 拿不到"控件级"的原生句柄给 wgpu 用；
- 把 wgpu 的纹理塞给 GSK 又需要 dma-buf（第 5 节，需 patch）。

这是 offscreen 路径只能回读的原因——**不是 wgpu 的能力问题，是宿主没有位置放第二块画布**。
GTK4/Wayland 通过子 surface、GTK4/X11 通过 toplevel 下的 X11 子窗口建立自己的呈现面。

---

## 3. 是否需要 patch wgpu-native

### 3.1 结论：本方案不需要

`webgpu.h` 里六种 surface source 全在（行号为 `3rdparty/wgpu/webgpu.h`）：

| 常量 | 行 | 对应平台 |
|---|---:|---|
| `WGPUSurfaceSourceWindowsHWND` | 3258 | Windows |
| `WGPUSurfaceSourceXlibWindow` | 3325 | Linux/X11 |
| `WGPUSurfaceSourceXcbWindow` | 3292 | Linux/X11 |
| `WGPUSurfaceSourceWaylandSurface` | 3225 | Linux/Wayland |
| `WGPUSurfaceSourceMetalLayer` | 3199 | macOS |
| `WGPUSurfaceSourceAndroidNativeWindow` | 3173 | Android |

所以只要"呈现目标是我们自己的原生 surface"，L1 就是现成能力。GTK4 需要做的只是
**从 GDK 借一个 toplevel 句柄，在它下面自己开一块子 surface**。

### 3.2 什么情况下才真的需要 patch

只有当目标变成"**让 GSK/GL 直接消费 wgpu 的纹理**"时才需要，即：

| 目标 | 需要 wgpu 提供 | 现实约束 |
|---|---|---|
| `GdkDmabufTexture`（GSK 零拷贝采样） | 从 `WGPUTexture` 导出 dma-buf fd + modifier | 需 `texture.as_hal::<Vulkan>()` + `vkGetMemoryFdKHR` + `VK_EXT_image_drm_format_modifier`；`webgpu.h` 里没有任何 raw handle / external memory 入口 |
| `GtkGLArea` 共享纹理 | EGLImage 导入/导出 | 同上，还需 GL/EGL 侧协商 |
| DXGI 共享句柄（Windows 与别的 GPU 消费者共享） | `ID3D12Resource` 导出 | 同上 |

代价是：在 wgpu-native 的 Rust FFI 层新增导出函数（wgpu-hal 的 `as_hal` 已存在，C 层没暴露），
同步改 `webgpu.h`，并跟随 wgpu 上游版本长期维护一个 fork。上游对这类"平台相关句柄"的接口
一贯谨慎，基本可以预期只能自持分支。

**因此本方案明确不走这条路**，理由见第 6 节。

---

## 4. 目标架构

### 4.1 一个抽象：host

```
前端 (gtk4 / gtk3 / win32 / cocoa)
   │  只实现：native surface + 位置 + 尺寸(物理像素) + 可见性
   ▼
WGPUPresentHost        ← 新增：统一几何/生命周期，唯一 present 入口
   ▼
WGPUPresent::present() ← 已有：上传 → 滤镜链 → 画到 surface → surfacePresent
```

现有 `WGPUPresentWindow`（`shared/wgpu_present.h:120-139`）已经是这个形状，只有三个纯虚函数：
`getClientSize()` / `createSurface()` / `isAlive()`。需要补的是：

```cpp
virtual void setClientSize(int width, int height, int scale); // Wayland 已有实现，提升为通用
virtual void setClientPosition(int x, int y);                 // 同上
virtual void setVisible(bool visible) {}                      // 新增：菜单遮挡时需要
```

`posix/shared/wgpu_present_linux.h:64-67` 里那两个"Wayland only"的方法正好提升为通用接口，
Windows 侧实现空操作即可。**这一步是纯重构，不改任何行为**，但它是后面所有工作的地基：
几何只在一处计算，才可能保证 wgpu 画的矩形和 GTK 认为的矩形逐像素一致（触控映射依赖它）。

### 4.2 几何的单一来源

`dstRects` 必须由"显示层"算出并同时用于两件事：wgpu 的绘制矩形、触控坐标反查。现在
GTK4 的 `display.cpp` 已经有 `compute_geometry()`，GTK3 有自己的一套；两者应当收敛到
`shared/` 的一个纯函数，输入（帧尺寸、布局、旋转、gap、控件尺寸、scale）输出两块屏幕的
设备像素矩形。

### 4.3 生命周期与回退

- `begin`/`kill` 由前端在 map/unmap、realize/unrealize、surface 重建时驱动；
- 任一条件不满足（无 `wl_subcompositor`、子窗口创建失败、后端为软件实现）一律回退到现有
  offscreen 路径，**行为与今天完全一致**；分数缩放不再触发回退，改走向上取整超采样（§6.6）；
- 开关分两层：设置里的 “Screen presentation = Software” 会真正停用 overlay（不再创建
  wgpu surface）；`DESMUME_GTK4_PRESENTATION=offscreen` 用于 A/B 与故障排查，强制走回退
  路径。没有独立的 overlay/offscreen 配置枚举。

---

## 5. 平台矩阵

| 平台 | 现状 | 要做的事 | 需要 patch | 风险 |
|---|---|---|---|---|
| Windows / Win32 | L1 | 无（可选：加呈现计时） | 否 | — |
| GTK3 / X11 | L1 | 无 | 否 | — |
| GTK3 / Wayland | L1 | 无 | 否 | — |
| **GTK4 / Wayland** | L1 首版已接通，待验收 | 自建子 surface（desync + 空输入区 + 位置/缩放同步），失败回退 GSK | **否** | 中 |
| **GTK4 / X11** | L1 首版已接通，待验收 | 以 toplevel 的 XID 为父建子 X 窗口 + 空 input shape + 菜单遮挡 | **否** | 中高 |
| macOS / Cocoa | L1（原生 Metal，不经 wgpu） | 无 | 否 | — |
| Android | 本仓库无前端；`3rdparty/libs` 有 `android-aarch64/libwgpu_native.so` | 接入时用 `ANativeWindow` source + JNI Surface | 否 | 未知 |

即：**多端里只有 GTK4 的两种会话类型需要新工作。**

---

## 6. GTK4 详细设计

### 6.1 取句柄

```c
GdkSurface *surface = gtk_native_get_surface(GTK_NATIVE(gtk_widget_get_native(widget)));
```

- Wayland：`gdk_wayland_surface_get_wl_surface(surface)`（`gdkwaylandsurface.h:44`，
  `GDK_AVAILABLE_IN_ALL`，不涉及版本门槛）。
- X11：`gdk_x11_surface_get_xid(surface)`（`gdkx11surface.h:56`，`GDK_DEPRECATED_IN_4_18`
  ——只是弃用告警，功能仍在；项目下限是 GTK 4.10，`meson.build:640`）。
- 显示连接：`gdk_wayland_display_get_wl_display()` / `gdk_x11_display_get_xdisplay()`。

### 6.2 Wayland：子 surface

直接复用 `LinuxWaylandPresentWindow` 的全部逻辑（`wgpu_present_linux.cpp:140-353`）：

1. `wl_compositor_create_surface()` 建子 surface；
2. 空 input region → 点击穿透（`:218-224`，触控/鼠标照常进 GTK）；
3. `wl_subcompositor_get_subsurface(child, gdk_surface)`；
4. `wl_subsurface_set_desync()`，位置 = 控件在 toplevel 内的逻辑坐标；
5. `wl_surface_set_buffer_scale(scale)`，尺寸 = 控件物理像素。

与 GTK3 的唯一差别是**位置和尺寸要动态跟随控件**（GTK3 里 drawing area 几乎不动，GTK4 里
工具栏折叠、窗口缩放都会移动它）。现有 `setClientPosition()` / `setClientSize()` 已经支持。

### 6.3 X11：子窗口

GTK4 没有子窗口，所以要自己开一个：

1. `XCreateSimpleWindow(parent = toplevel XID, ...)`，尺寸 = 控件物理像素，位置 = 控件在 toplevel 内坐标；
2. `XShapeCombineRectangles(..., ShapeInput, ...)` 置空输入区，保证点击穿透（Wayland 的对应做法）；
3. `XMapWindow()`；
4. 生成 surface：`WGPUSurfaceSourceXlibWindow`。

关键点：**X 会自动把子窗口区域从父窗口的绘制中裁剪掉**，所以 GSK 无论是用 GL 还是 Cairo
渲染 toplevel，都不会覆盖子窗口内容——这是这个方案能在 GTK4 下成立的原因。

### 6.4 遮挡与层级

- **X11**：子窗口永远盖在父窗口之上，包括 GTK 自己弹出的右键菜单/下拉框（它们是同一个
  toplevel 内的 GSK 绘制，不是独立窗口）。因此必须在 `GtkPopover`/`GtkPopoverMenu` 显示时
  `setVisible(false)`、关闭时恢复。这是本方案里最容易漏、也最容易"看起来像 bug"的一处。
- **Wayland**：popup 是 sibling surface，层级由 compositor 按 xdg-shell 规则决定，一般 popup
  在 subsurface 之上；仍需实测（右键菜单、配置对话框、文件选择器）。

### 6.5 HUD

GTK4 目前**没有 HUD 实现**（`gtk4/` 下除注释外无 OSD 代码），所以现在没有迁移负担。但要立一条
硬约束：**将来给 GTK4 加 HUD，必须走 `WGPUPresentOverlay`（复用 GTK3 的 `DESMUME_WGPU_OSD`，
同一 device），不能再往 CPU 帧里画**——overlay 会把它整块盖掉。

### 6.6 分数缩放

- 整数 scale：直接支持（`gdk_surface_get_scale_factor()` + `wl_surface_set_buffer_scale`）。
- 分数 scale：协议上 `wl_surface.set_buffer_scale()` 只收整数，但可以走**向上取整超采样**：
  buffer 按 `ceil(scale)` 分配（1.5 → 2），surface 尺寸仍等于控件逻辑尺寸，合成器把 2x 内容降到
  1.5x 设备像素。几何与触控不受影响，代价是合成器多一次降采样；换来的是 overlay 不再因分数缩放
  关闭，滤镜链也能在更高的源分辨率上工作。`gdk_surface_get_scale()`（GTK ≥ 4.12）提供真实分数，
  `display_scale_factor()` 统一取 ceil。上传/链的像素数按 `(ceil/scale)^2` 增加（1.5x 约 1.78 倍），
  比回读 + GSK 重采样便宜，但仍应在 1.25/1.5 的真机上核对 `gpu` 段耗时。
- 真正的 1:1 仍要靠 `wp_viewporter`（buffer 按分数尺寸分配、destination 设成逻辑尺寸）；
  `wayland-protocols/stable/viewporter` 与 `wayland-scanner` 都在，可在 meson 里生成头文件。
  这是后续优化项，不再是启用 overlay 的前提。

### 6.7 与已提交改动的关系

`fa6b70d8` 引入的 `desmume_display_get_target_size()`（滤镜链目标 = 屏幕设备像素）与
`desmume_display_set_gpu_filter_active()`（强制 LINEAR 采样）在 overlay 路径下**不再是必需的**：
链的目标天然等于控件物理像素，最终也不经过 GSK 采样。但**不要删除**——它们是 offscreen
回退路径的正确行为，回退时仍然需要。

### 6.8 呈现细节

- `presentMode` 不能只跟随 vsync 开关：overlay 的 swapchain 通常有 2–3 帧排队，比现在
  "同步回读 + GSK 立刻画"多 1–2 帧延迟。给一个可选 `Mailbox/Immediate` 更稳妥。
- 帧率上限仍由核心控制（`frameSkip`/limiter），不要把呈现延迟算进节奏。

---

## 7. 备选路线与为什么不走

| 路线 | 收益 | 代价 | 结论 |
|---|---|---|---|
| 异步回读（readback ring，`mapAsync` 不等待） | 去掉同步停顿，不改 GTK 层 | 带宽与两次拷贝仍在；固定多 1–2 帧延迟 | **作为 overlay 的兜底优化保留**，不是替代 |
| 纹理共享（dma-buf / DXGI 共享句柄 / IOSurface） | 真正的零拷贝进 GSK | 需 patch wgpu；GTK ≥ 4.14（项目下限 4.10）；X11 需 DRI3；`GSK_RENDERER=cairo` 下失效；长期维护 fork | 不走 |
| Vulkan 重写呈现层 | 去掉 wgpu dll / FreeBSD | 每个平台的窗口/同步/格式全部重写；Windows 上无收益（D3D12 已是最优）；FreeBSD 用 Vulkan 也得自己建 surface | 不走 |
| **自建原生子 surface（本方案）** | L1，零 patch，复用既有三套适配器 | GTK4 两处平台特定代码 | **采用** |

补充一点：**Vulkan 不是"零拷贝"的必要条件。** Linux 侧那趟往返的卡点是 GSK 吃不下 wgpu 的
纹理，而不是 wgpu 跑在什么 API 上；用现在的 wgpu + 子 surface 就能把往返消掉。

---

## 8. 分阶段落地

| 阶段 | 内容 | 产物 | 验收 |
|---|---|---|---|
| **P1** ✅ | `WGPUPresentHost` 抽象：把 `setClientSize/Position/Visible` 提升为通用接口；几何计算收敛到 `shared/` 纯函数；Windows 与 GTK3 接入新接口 | 纯重构，行为不变 | 三个前端编译通过；截图逐像素对比与改动前一致 |
| **P2** 🟡 | GTK4 / Wayland overlay：子 surface + 位置/尺寸跟随 + `present()` 取代 `presentOffscreen()` + 回退开关 | 已实现首版；待 Wayland 真机交互验收 | 见第 9 节指标；拖动/缩放窗口无错位；触控正常 |
| **P3** 🟡 | GTK4 / X11 子窗口：`XCreateSimpleWindow` + 空 input shape + 菜单遮挡 hook | 首版已实现；XWayland 下已做缩放、移动与菜单回归 | 真 X11 compositor、输入穿透及其他弹窗仍待验收 |
| **P4** ✅ | 度量与回归：native 呈现计时、native/offscreen 路径计数、profile 文档 | GTK4/WebGPU 本地构建及实机采样通过 | 稳定窗口 native 呈现持续成功且无 offscreen readback；交互回归由 P2/P3 跟踪 |
| **P5**（可选，暂缓） | 仅对原生 BGR555 输入跳过 CPU 转换，直接上传 16bpp 数据并在 GPU 解包 | 理论上传字节数减半；当前实测收益不足以优先实施 | 像素等价；不改变默认 18-bit 色深 |

P5 的前提是把 HUD 全部搬到 overlay（否则 CPU 侧仍要合成）。它是纯优化，可以最后做。

### 8.1 P1 实施记录（已完成，`c4d9a46a`）

落地的内容：

- `WGPUPresentWindow` 新增 `setClientSize()` / `setClientPosition()` / `setVisible()`，
  默认实现为空；Wayland 适配器 `override` 前两个，Win32/X11 继续用默认。
- `WGPULinuxDisplay::setClientSize/Position` 改为无条件转发给适配器（原先靠
  `static_cast<LinuxWaylandPresentWindow*>` + `_wayland` 判断），前端不必再知道后端是哪一种。
- 新增 `posix/shared/wgpu_present_layout.h`：布局算术（bw/bh、fit、scale、hybrid 大屏比例、
  每屏矩形、`p' = (p - fit/2) * scale`）以纯函数形式收敛到一处，GTK4 的 `Geometry` 变成它的
  `typedef`，`compute_geometry()` / `screen_rect()` / `scale_rect()` 全部改为调用它。
- GTK3 的几何**没有动**：它走的是 cairo 矩阵那条路，搬运它属于独立一步，等 overlay 路径
  稳定后再做。
- `setVisible()` 由 P3 的 GTK4/X11 菜单遮挡处理调用，用于在 Popover 显示期间隐藏原生子窗口。

等价性验证方式（不是靠肉眼）：

- 对拍程序 `layout_equiv.cpp` 用公开 API 驱动 48 个用例（5 种布局 × 旋转 × gap × swap ×
  显式 hybrid 比例），每组打印滤镜链目标尺寸 + 两屏各 3 个点的 widget→NDS 映射；
  用 HEAD 的 `display.cpp` 与本版各编一份二进制，输出**逐字节相同**。
- 两个前端（gtk3 / gtk4）均编译通过且无新增告警；WSLg 下带 ROM 跑 360 帧，
  `DESMUME_GTK4_PROFILE` 的 `convert` / `gpu` 两段数值与重构前同量级。

### 8.2 P2 首版实施记录（GTK4 / Wayland）

- GTK4 的 `DesmumeDisplay` 在 Wayland 上通过 toplevel `wl_surface` 建立独立的
  `wl_subsurface`，每帧同步控件逻辑坐标、物理像素尺寸与整数 buffer scale；窗口尺寸、
  控件位置或 native surface 变化时更新/重建适配器。临时 unmap 保留 presenter；surface
  更换或 widget dispose 时销毁子 surface，避免在 GTK renderer teardown 阶段提前释放 WGPU 设备。
- presenter 的目的矩形从共享 `WGPUPresentLayout` 计算，覆盖旋转、swap、gap、单屏与
  hybrid 布局；WebGPU presenter 同时承担已选 GPU upscaler，因此 native 路径没有
  `presentOffscreen()` 的 map/readback 等待。
- Wayland 直接路径仅在 GTK4 Wayland + WebGPU 构建中启用；其他后端、无可用 surface、
  初始化失败或呈现失败时回到既有 GSK 路径。呈现失败会销毁 overlay 并恢复 offscreen GPU filter。
- 可用 `DESMUME_GTK4_PRESENTATION=offscreen` 强制走回退路径做 A/B；overlay 是默认
  Wayland 路径，但设置里的 “Screen presentation = Software” 会关闭它（见 §8.6）。菜单层级、
  触控、不同缩放屏幕和窗口拖动仍需按第 9 节在真实 compositor 上验收；GTK4/X11 行为见 P3 记录。
- 本地 GTK4/Wayland + WebGPU 构建通过。当前验证尚不包含实际 Wayland compositor 的
  运行回归，因此 P2 仍标为待验收。

### 8.3 P3 首版实施记录（GTK4 / X11）

- 有 X11 与 X Shape 支持时，在 GTK toplevel XID 下创建独立 X11 子窗口，并将 `ShapeInput`
  设为空，使鼠标/触控继续由 GTK 收到；位置和尺寸按 GTK scale factor 转为物理像素。
- 通过 GTK `map` / `unmap` emission hooks 追踪属于当前 toplevel 的 `GtkPopover`，菜单弹出时
  隐藏子窗口，关闭后恢复。若 hook 无法安装或 X Shape 不可用，不启用 X11 overlay，保留 GSK 回退。
- GTK4 + WebGPU 的本地构建通过；编译器对 GTK 4.18 已弃用的 X11 handle accessor 发出告警。
- 当前 Wayland 会话中强制 `GDK_BACKEND=x11`（XWayland）并运行 synthetic-frame 窗口：缩放与移动后
  子窗口仍贴合显示区域；打开 File Popover 时子窗口变为 unmapped，关闭后恢复 mapped；Alt+F4 正常退出。
- 这只验证了 XWayland 的几何跟随、File Popover 遮挡和正常关闭。真 X11 compositor/WM、输入穿透、
 右键菜单/对话框及触控仍待验收，故 P3 保持部分验收状态。

### 8.4 P4 首版度量（GTK4）

- `DESMUME_GTK4_PROFILE=1` 的 `gpu` 样本覆盖 native presenter 的调用时间；`present` 样本单独记录成功的 native WebGPU surface present 耗时。两者都是 CPU monotonic wall-time，不是 GPU timestamp。
- `routes` 行报告成功的 `native-present` 数与 offscreen `presentOffscreen()` 调用次数
  (`offscreen-readback-attempts`)。持续运行 native overlay 时，应看到 native 计数增长且 readback attempts 为 0。
- 用户实机采样：首个 120 帧窗口 `native-present=120`、`offscreen-readback-attempts=1`；随后 15 个窗口均为
  `native-present=120`、`offscreen-readback-attempts=0`。首窗的单次 offscreen 调用很可能来自启动/切换阶段的过渡帧；后续稳定窗口满足零 readback。
- 稳定窗口的 `gpu` 均值为 260–447 µs、p95 为 328–687 µs；`present` 均值为 242–433 µs、p95 为 308–672 µs。首窗 `gpu` 最大值 117 ms，另有一个后续窗口出现约 10.6 ms 的孤立峰值；其余稳态样本处于链耗时量级。
- profiling 关闭时不读取时钟、不采样。P4 的呈现路径与计时指标通过；XWayland 下的缩放、移动、
  File Popover 和正常关闭已做初步回归，Wayland 原生路径及输入穿透/触控仍待验证。

### 8.5 P5 评估（暂缓）

- 用户实测 `convert` 均值约 33–44 µs，而 `gpu` 均值为 260–447 µs、native `present` 均值为
  242–433 µs；目前没有证据表明 CPU 色彩转换是呈现瓶颈。
- GTK4 默认 3D 色深是 18-bit；只有帧本身为 BGR555 时才能无损直传，不能为了优化把默认输出降为
  15-bit。当前建议暂不实现 P5，除非后续在 15-bit 模式下测得上传成为瓶颈。
- 同一帧从 32bpp BGRA 改为 16bpp BGR555，上传字节数理论上是减半而非降至四分之一；以标准
  256×384 帧为例，约从 0.375 MiB 降至 0.188 MiB。若将来实现，仍需逐像素验证 GPU 解包结果。

### 8.6 呈现层修复（2026-11-29）

首版实现暴露了一个**不可回退**的失败模式：`WGPUPresent` 请求 adapter 时没有绑定 surface，且在
`wgpuSurfaceGetCapabilities()` 失败后仍继续配置 swap chain。wgpu-native 对
`wgpuSurfaceConfigure()` 的校验错误直接 `panic!`，C 调用方无法捕获，“失败就回退 GSK”因此失效。
在 WSLg（Mesa EGL 拿不到 `/dev/dri`，同进程的 3D 渲染器在 mask 0 下落到 OpenGL adapter）上实测：
Wayland 与 XWayland 都在首帧 abort，报 `Surface does not support the adapter's queue family`。

修复内容：

- `shared/wgpu_present.cpp`：surface 在请求 adapter 之前创建，并让
  `WGPURequestAdapterOptions.compatibleSurface` 指向它；新增 `QuerySurfaceCapabilities()`，
  caps 查询失败或 `formatCount` / `presentModeCount` 为 0 时返回 false，由前端走自己的呈现路径。
- `gtk4/emulation.*`：新增 `desmume_emu_presentation_enabled()`；设置里的软件行不再启动 overlay。
  `main.cpp` 把保存的 mask 0 解析为第一个可用 WebGPU 后端，避免把 “auto” 交给 wgpu 选到不能
  呈现的 adapter；“软件”由独立标志表达，不再和 API 的 0 混淆。
- `gtk4/display.cpp`：分数缩放改为向上取整超采样（`display_scale_factor()`，GTK ≥ 4.12 用
  `gdk_surface_get_scale()` 取真实分数），overlay 不再因分数缩放关闭；GTK 4.18 的 X11 访问器
  弃用告警用 `G_GNUC_BEGIN_IGNORE_DEPRECATIONS` 包住。
- `shared/wgpu_display_linux.cpp`：`begin()` 失败时调用 `_present.kill()`，释放半初始化的
  device/surface，重试不再带着旧实例。

验证：Arch WSL 构建通过（零新增告警）；WSLg 下把后端强制为 GL 时，Wayland 与 XWayland 都输出
`GTK4: native WebGPU overlay unavailable; using GSK presentation` 并继续运行，不再 abort；默认
（软件呈现）配置不再创建 surface。**真实 compositor 上的 native 呈现尚未复测**：本机没有可呈现的
Vulkan adapter，P2/P3 的验收状态不变。

---

## 9. 验收指标

按重要性排序，前两条是"是否达成 L1"的硬指标：

1. **稳态 overlay 不执行 `shared/wgpu_present.cpp` 的 offscreen readback 分支**；profile 应报告
   `native-present` 持续增长、`offscreen-readback-attempts=0`。首次启动/切换帧可单独观察。
2. **每帧不再有 `wgpuBufferMapAsync` / `wgpuDevicePoll(wait=true)`**（GTK4 主线程上不应出现
   任何阻塞等待）。
3. `DESMUME_GTK4_PROFILE=1` 的 `gpu` 段（native 模式：上传 + 链 + 绘制 + 呈现）在真机上应为**链耗时量级**
   （数百 µs 到 1 ms）。作为参照：链本身实测只占 0.2–1 ms，而滤镜耗时与 pass 数无关、与回读
   字节数线性相关，说明成本全在搬运上。
4. 帧率不下降、RSS 不上升（现在每帧要额外分配/持有整帧纹理）。
5. 交互回归：窗口缩放、全屏、多显示器（不同 scale）、拖动窗口、右键菜单、触控/鼠标、
   旋转、混合布局、单屏布局。

---

## 10. 风险登记

| 风险 | 影响 | 缓解 |
|---|---|---|
| X11 子窗口在个别合成 WM 下出现一帧错位 | 视觉抖动 | 只把 X11 作为 overlay 的第二档；保留 offscreen 回退；错误时自动降级 |
| Wayland 分数缩放 | 合成器多一次降采样，边缘略软 | 向上取整超采样（1.5 → 2x buffer），overlay 保持开启；真正 1:1 待 `wp_viewporter` |
| adapter 无法呈现到 surface（GL/软件/远程会话） | 进程 abort，回退失效 | 已修：请求 adapter 时绑定 `compatibleSurface`，caps 失败即返回 false（§8.6） |
| popup 与 overlay 的层级 | 菜单被盖住 | X11 用 `setVisible(false)`；Wayland 实测并记录 |
| HUD 将来若走 CPU 合成 | 被 overlay 盖掉 | 在 `gtk4/` 里写明约束（第 6.5 节） |
| P1 抽象抽错导致 P2/P3 返工 | 工期 | P1 必须把 Windows 也接进来（它最简单），用它验证抽象是否够用 |
| 呈现延迟增加 1–2 帧 | 手感 | `presentMode` 可配；对比测试 |
| 旧路径与新路径并存导致双份逻辑腐烂 | 维护 | 回退路径冻结（只修 bug），新路径是默认 |

---

## 11. 附录：关键代码位置

| 主题 | 位置 |
|---|---|
| 呈现抽象基类 | `shared/wgpu_present.h:120-139` |
| present / presentOffscreen 声明 | `shared/wgpu_present.h:205-225` |
| 上传 | `shared/wgpu_present.cpp:2230` |
| 滤镜链目标 = dst rect 尺寸 | `shared/wgpu_present.cpp:2288` |
| 取 swapchain 纹理 / 提交呈现 | `shared/wgpu_present.cpp:2180` / `:2614` |
| 回读（L0 的全部代价） | `shared/wgpu_present.cpp:2548-2610` |
| Win32 适配器 | `windows/wgpu_present_win32.cpp:49-59` |
| Windows 呈现调用点 / 显示线程 | `windows/display.cpp:754` / `:759` |
| Windows CPU 格式转换 | `windows/display.cpp:879-905` |
| X11 / Wayland 适配器 | `posix/shared/wgpu_present_linux.cpp:35-88` / `:140-353` |
| Wayland 空输入区与 desync | `posix/shared/wgpu_present_linux.cpp:218-241` |
| GTK3 句柄分发 | `posix/gtk/main.cpp:2717-2746` |
| GTK3 GPU OSD（HUD 参考实现） | `posix/gtk/main.cpp:2748+` |
| GTK4 回读调用点 | `posix/gtk4/emulation.cpp:511-514`、`:2943` |
| GTK4 几何计算 | `posix/gtk4/display.cpp`（`compute_geometry()`） |
| surface source 常量 | `3rdparty/wgpu/webgpu.h:3173/3199/3225/3258/3292/3325` |
| macOS 原生 Metal 呈现 | `cocoa/userinterface/CocoaDisplayView.mm:580`、`MacMetalDisplayView.mm`、`MacMetalOSD*` |

---

## 12. 一句话总结

把"呈现目标"从 GSK 换成我们自己的原生 surface，L1 就能通吃：**wgpu 一行不用改**，
Windows / GTK3 / macOS 已经在这条路上，要写的只有 GTK4 的两个 host 适配器，以及一套让
几何与生命周期只有一处来源的抽象。
