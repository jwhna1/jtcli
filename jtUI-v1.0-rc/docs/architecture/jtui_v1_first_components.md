# jtUI V1 首批组件落地文档

- 时间：2026-04-24
- 作者：曾能混 <jwhna1@gmail.com>
- 维护：jtai 团队 / jtUI 项目组

> **状态（2026-04-25 更新）**：本文档为首批 8 件组件**立项时**的范围与策略快照，§5 / §6 描述的能力清单和下一阶段顺序已经被实际进展超越（Theme/Token 注册表、媒体后端、Direct2D 渲染、25+ 组件、Gallery 等已落地）。当前能力与差距以 [`spec_vs_code_gap.md`](./spec_vs_code_gap.md) 为准；本文件作为历史立项记录保留。

## 1. 文档目标

这份文档用于明确 `jtUI` 第一批通用组件的落地范围、代码入口、实施原则和下一阶段开发顺序。

当前文档对应的首批组件共 8 个：

- `WindowFrame`
- `TitleBar`
- `Button`
- `TextInput`
- `Checkbox`
- `Tabs`
- `Gauge`
- `Dialog`

## 2. 参考策略

`jtUI` 当前阶段参考成熟 Vue UI 组件库，但不引入 Vue runtime，不复用 DOM，也不复用浏览器 CSS 机制。

参考重点如下：

- `Element Plus`：基础交互组件结构、表单控件交互细节
- `Naive UI`：属性设计、主题覆盖和较干净的 API 风格
- `Arco Design Vue`：专业桌面感、工作台气质、工具区与内容区比例
- `PrimeVue`：组件体系和设计系统分离的思路

## 3. 当前落地原则

- 使用 `Widget -> PaintContext -> Win32 HDC` 的最小绘制路径
- 每个组件自己产出绘制命令，不让平台层反向了解组件细节
- 当前先用手工 frame 验证组件视觉和边界，后续再补 layout 自动排布
- 先做可见和可扩展，再补完整交互、主题、动画和无障碍

## 4. 代码落点

当前首批组件的头文件位置如下：

- `WindowFrame`：`widgets/basic/include/hui/widgets/basic/window_frame.hpp`
- `TitleBar`：`widgets/basic/include/hui/widgets/basic/title_bar.hpp`
- `Button`：`widgets/common/include/hui/widgets/common/button.hpp`
- `TextInput`：`widgets/common/include/hui/widgets/common/text_input.hpp`
- `Checkbox`：`widgets/common/include/hui/widgets/common/checkbox.hpp`
- `Tabs`：`widgets/common/include/hui/widgets/common/tabs.hpp`
- `Gauge`：`widgets/common/include/hui/widgets/common/gauge.hpp`
- `Dialog`：`widgets/common/include/hui/widgets/common/dialog.hpp`

绘制命令定义位于：

- `runtime/render/include/hui/render/paint_context.hpp`

Win32 回放和最小窗口循环位于：

- `runtime/app/src/application.cpp`

首批组件预览示例位于：

- 立项时为 `examples/hello_ui/main.cpp`；2026-04-25 起该示例已下线，对应展示场景由 `examples/gallery/` 全量覆盖。

## 5. 当前已完成能力

> 以下为 2026-04-24 立项时的状态快照，提到 `hello_ui` 的条目对应当时仅有的最小预览示例；当前实际能力请参考 [`spec_vs_code_gap.md`](./spec_vs_code_gap.md)。

### 5.1 已实现

- `hello_ui` 已经可以弹出真实 Win32 窗口并维持消息循环
- `hello_ui` 当前默认使用无边框窗口，并走 `jtUI` 自己的 `TitleBar`
- 首批 8 个组件已具备最小绘制实现
- `PaintContext` 已支持：
  - `fill_rect`
  - `stroke_rect`
  - `draw_text`
- 当前已接入的最小交互：
  - `TitleBar` 可拖拽窗口
  - `TitleBar` 自定义最小化 / 最大化 / 关闭按钮
  - `Button` 支持 hover / pressed / click
  - `TextInput` 支持 focus、基础字符输入和退格
  - `Checkbox` 支持点击切换
  - `Tabs` 支持点击切换 active item
  - `Dialog` 支持 confirm 按钮关闭
- `hello_ui` 已能展示：
  - 窗口框线
  - 标题栏
  - 按钮
  - 输入框
  - 复选框
  - Tabs
  - Gauge
  - Dialog
  - `RealtimeCanvas` 预览区

### 5.2 当前仍是最小实现

- 还没有完整通用事件系统、统一命中测试框架和事件冒泡机制
- 没有自动布局系统
- 没有统一 design token 注册表
- 没有字体系统和动画系统
- `Dialog` 还没有完整模态管理、焦点锁定和遮罩层策略
- `Tabs` 只有标签栏切换，没有内容容器和动画过渡
- `TextInput` 还没有光标、选区、输入法和剪贴板能力
- `TitleBar` 还没有系统图标区、窗口菜单和双击细节完善

## 6. 下一阶段实施顺序

建议下一轮严格按下面顺序推进：

1. `WindowFrame` / `TitleBar`
   - 无边框拖拽
   - 最小化 / 最大化 / 关闭按钮
   - Windows 非客户区行为适配

2. `Button` / `TextInput` / `Checkbox`
   - hover / pressed / focused / disabled 状态
   - 键盘焦点切换
   - 输入法和文本编辑基础支持

3. `Tabs`
   - active item 状态切换
   - 内容面板绑定
   - 滚动与溢出策略

4. `Gauge`
   - 多样式皮肤
   - 阈值颜色
   - 实时数据绑定

5. `Dialog`
   - 模态层管理
   - 按钮槽位
   - 内容区滚动和尺寸约束

## 7. 与 jtUI 主线的关系

这批组件的意义不是“先把控件数量做多”，而是先把 `jtUI` 最核心的通用 GUI 能力立起来：

- 能做桌面窗口壳层
- 能做常见表单交互
- 能做专业工作台导航
- 能承接后续多媒体和高频实时区域

只有这批基础组件站住，后面的 `Timeline`、`WaveformView`、`VideoView`、`LevelMeter` 才会有稳定落点。
