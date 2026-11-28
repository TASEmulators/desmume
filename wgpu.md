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
   "零回读"这一档上；只有 GTK4 走 `presentOffscreen()` → 回读 → `GdkMemoryTexture` → GSK 采样。
3. **"完全零拷贝"（连 CPU→GPU 上传都省掉）做不到**，因为核心是软件光栅化器，帧天生在
   CPU 内存里。可达到的上限是"每帧一次上传 + GPU 内绘制 + 合成器零拷贝"。
4. 工作量集中在 GTK4 的两个 host 适配器（Wayland 子 surface / X11 子窗口）+ 一套统一的
   几何与生命周期抽象，约 2 周；其余平台是核对与可选的少量优化。

---

## 1. 口径：把"零拷贝"分成三级

| 级别 | 每帧数据流 | 端到端拷贝次数 | 谁在这一档 |
|---|---|---|---|
| **L0** | GPU 渲染 → 回读 CPU → 再上传成纹理 → 采样上屏 | 3~4 次 + 一次同步等待 | **GTK4**（仅此一处） |
| **L1** | CPU→GPU 1 次上传 → GPU 内滤镜/绘制 → 合成器直接呈现 | 1 次（核心帧上传） | Windows、GTK3 X11、GTK3 Wayland、macOS |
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

### 1.2 L0 的账（GTK4 现状）

```
核心帧(BGRA, CPU) → writeTexture → videoTex → 滤镜链 → offscreenTex
   → CopyTextureToBuffer → MapAsync + wgpuDevicePoll(wait=true) → memcpy 解 padding
   → GdkMemoryTexture → GSK 上传成 GPU 纹理 → 采样到窗口
```

对应代码：

- `gtk4/emulation.cpp:511-514` 建离屏目标，`:2943` 每帧 `presentOffscreen()`；
- `shared/wgpu_present.cpp:2548-2610` 是那段 `MapAsync` + 忙等 + 逐行 `memcpy`；
- `gtk4/display.cpp` 把结果包成 `GdkMemoryTexture`，由 GSK 采样（GPU 滤镜激活时强制 LINEAR）。

这条路上，滤镜链本身只占 0.2–1 ms（WSL/llvmpipe 环境实测，见第 9 节；真机更快），
其余全是这次往返。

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

这就是当前只能回读的原因——**不是 wgpu 的能力问题，是宿主没有位置放第二块画布**。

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
- 任一条件不满足（无 `wl_subcompositor`、子窗口创建失败、后端为软件实现、分数缩放未处理）
  一律回退到现有 offscreen 路径，**行为与今天完全一致**；
- 配置项 `presentationWGPU = overlay | offscreen` 用于 A/B 与故障排查。

---

## 5. 平台矩阵

| 平台 | 现状 | 要做的事 | 需要 patch | 风险 |
|---|---|---|---|---|
| Windows / Win32 | L1 | 无（可选：加呈现计时） | 否 | — |
| GTK3 / X11 | L1 | 无 | 否 | — |
| GTK3 / Wayland | L1 | 无 | 否 | — |
| **GTK4 / Wayland** | L0 | 取 toplevel 的 `wl_surface`，自建子 surface（desync + 空输入区 + 位置/缩放同步） | **否** | 中 |
| **GTK4 / X11** | L0 | 以 toplevel 的 XID 为父建子 X 窗口 + 空 input shape + 菜单遮挡 | **否** | 中高 |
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

1. `XCreateWindow(parent = toplevel XID, ...)`，尺寸 = 控件物理像素，位置 = 控件在 toplevel 内坐标；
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
- 分数 scale：需要 `wp_viewporter` 给子 surface 设 destination。系统里
  `wayland-protocols/stable/viewporter` 与 `wayland-scanner` 都在，可在 meson 里生成头文件。
- 第一版可以**先退化为回退路径**，把分数缩放作为独立小项（配置少、验证成本高）。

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
| **P2** | GTK4 / Wayland overlay：子 surface + 位置/尺寸跟随 + `present()` 取代 `presentOffscreen()` + 回退开关 | 可用特性 | 见第 9 节指标；拖动/缩放窗口无错位；触控正常 |
| **P3** | GTK4 / X11 子窗口：`XCreateWindow` + 空 input shape + 菜单遮挡 hook | 可用特性 | 同上；右键菜单/对话框不被遮挡 |
| **P4** | 度量与回归：`present()` 内不再有回读的计数器、呈现计时、文档 | 可观测性 | `DESMUME_GTK4_PROFILE` 的 `gpu` 段落到链耗时量级 |
| **P5**（可选） | L1+：跳过 CPU 的 555→8888 转换，直接上传 555（0.19 MB/帧，是现在的 1/4 带宽），在 GPU 里做反包 + 背光 uniform | 降低唯一一次上传的成本 | 上传带宽下降 4×；画面与现在逐像素一致 |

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
- `setVisible()` 只声明、还没有调用者，第一个使用者是 P3 的 X11 菜单遮挡。

等价性验证方式（不是靠肉眼）：

- 对拍程序 `layout_equiv.cpp` 用公开 API 驱动 48 个用例（5 种布局 × 旋转 × gap × swap ×
  显式 hybrid 比例），每组打印滤镜链目标尺寸 + 两屏各 3 个点的 widget→NDS 映射；
  用 HEAD 的 `display.cpp` 与本版各编一份二进制，输出**逐字节相同**。
- 两个前端（gtk3 / gtk4）均编译通过且无新增告警；WSLg 下带 ROM 跑 360 帧，
  `DESMUME_GTK4_PROFILE` 的 `convert` / `gpu` 两段数值与重构前同量级。

---

## 9. 验收指标

按重要性排序，前两条是"是否达成 L1"的硬指标：

1. **`shared/wgpu_present.cpp` 的 offscreen 分支在 overlay 模式下不被执行**（加一个计数器或
   断言；`d.offscreen == false`）。
2. **每帧不再有 `wgpuBufferMapAsync` / `wgpuDevicePoll(wait=true)`**（GTK4 主线程上不应出现
   任何阻塞等待）。
3. `DESMUME_GTK4_PROFILE=1` 的 `gpu` 段（上传 + 链 + 绘制 + 呈现）在真机上应为**链耗时量级**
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
| Wayland 分数缩放未处理 | 画面模糊/错位 | 第一版该配置直接回退；后续接 `wp_viewporter` |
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
