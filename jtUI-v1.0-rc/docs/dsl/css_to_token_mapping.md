# CSS variable → jtUI token 映射规约

- 时间：2026-04-25
- 维护：jtai 团队（曾能混 <jwhna1@gmail.com>）
- 状态：**规约草案**（vue 摄取工具链 V2 候选，尚未实现；本文件先把映射约定固化下来，工具链上线时按此实现）

## 0. 用途

`vue_component_ingestion_strategy.md` 描述的 `.vue → .hui + tokens + C++ 骨架` 流水线里，"design token 上游"环节负责把 Vue 组件库（Element Plus / Naive UI / Arco / PrimeVue）的 CSS variable 映射到我们的 `SemanticColor` 字段。

工具链未启动，但映射规约可以先定下来：

1. 让组件库选型 / token 重命名讨论有依据
2. 等工具链上线时，映射表就是配置文件而非代码（规约稳定 = 工具实现成本低）
3. `RealtimeSource` / `Theme` 已就位，token 注册表是 vue 摄取链最后一环；规约一旦稳定，剩下的就是写解析器

## 1. 命名规则

源（CSS variable）：四大组件库都用 `--` 前缀的标准 CSS custom property，按主题语义命名（例如 `--el-color-primary`）。

目标（jtUI token）：`runtime/theme/include/hui/theme/semantic_colors.hpp` 的 `SemanticColor` 字段，全部小写下划线（`accent` / `bg_surface` / `text_primary` 等）。

工具链解析时按"前缀剥离 + 语义对齐"两步：先剥库名前缀（`--el-`、`--naive-`、`--arco-`、`--p-`），再按表查目标字段。

## 2. 映射表

### 2.1 强调色（accent 家族）

| Element Plus | Naive UI | Arco Design | PrimeVue | jtUI SemanticColor |
|---|---|---|---|---|
| `--el-color-primary` | `--n-color-primary` | `--color-primary-6` | `--p-primary-color` | `accent` |
| `--el-color-primary-light-3` | `--n-color-primary-hover` | `--color-primary-5` | `--p-primary-hover-color` | `accent_hover` |
| `--el-color-primary-dark-2` | `--n-color-primary-pressed` | `--color-primary-7` | `--p-primary-active-color` | `accent_pressed` |
| `--el-color-primary-light-9` | `--n-color-primary-suppl` | `--color-primary-1` | `--p-primary-50` | `accent_soft` |
| `--el-color-white` | `--n-color-base` (on primary) | `--color-white` | `--p-primary-contrast-color` | `accent_fg` |

### 2.2 背景层级

| Element Plus | Naive UI | Arco Design | PrimeVue | jtUI |
|---|---|---|---|---|
| `--el-bg-color-page` | `--n-color-base` | `--color-bg-1` | `--p-content-background` | `bg_base` |
| `--el-bg-color` | `--n-color-modal` | `--color-bg-2` | `--p-surface-card` | `bg_surface` |
| `--el-bg-color-overlay` | `--n-color-popover` | `--color-bg-3` | `--p-surface-section` | `bg_surface_alt` |
| `--el-fill-color-light` | `--n-color-elevated` | `--color-bg-4` | `--p-surface-overlay` | `bg_raised` |
| `--el-overlay-color` | `--n-modal-mask` | `--color-mask-bg` | `--p-mask-background` | `bg_overlay` |

### 2.3 文本

| Element Plus | Naive UI | Arco Design | PrimeVue | jtUI |
|---|---|---|---|---|
| `--el-text-color-primary` | `--n-text-color-1` | `--color-text-1` | `--p-text-color` | `text_primary` |
| `--el-text-color-regular` | `--n-text-color-2` | `--color-text-2` | `--p-text-secondary-color` | `text_secondary` |
| `--el-text-color-secondary` | `--n-text-color-3` | `--color-text-3` | `--p-text-muted-color` | `text_muted` |
| `--el-text-color-disabled` | `--n-text-color-disabled` | `--color-text-4` | `--p-text-disabled-color` | `text_disabled` |

### 2.4 边框 / 分隔线

| Element Plus | Naive UI | Arco Design | PrimeVue | jtUI |
|---|---|---|---|---|
| `--el-border-color` | `--n-border-color` | `--color-border-2` | `--p-content-border-color` | `border` |
| `--el-border-color-darker` | `--n-divider-color` | `--color-border-3` | `--p-content-border-color-strong` | `border_strong` |
| `--el-border-color-light` | `--n-divider-color` | `--color-border-1` | `--p-divider-color` | `divider` |

### 2.5 输入控件

| Element Plus | Naive UI | Arco Design | PrimeVue | jtUI |
|---|---|---|---|---|
| `--el-input-bg-color` | `--n-input-color` | `--color-fill-2` | `--p-inputtext-background` | `field_bg` |
| `--el-input-hover-border` | `--n-input-color-hover` | `--color-fill-3` | `--p-inputtext-hover-background` | `field_bg_hover` |
| `--el-input-focus-border-color` | `--n-input-color-focus` | `--color-fill-4` | `--p-inputtext-focus-background` | `field_bg_active` |
| `--el-input-border-color` | `--n-input-border` | `--color-border-2` | `--p-inputtext-border-color` | `field_border` |
| `--el-input-focus-border` | `--n-input-border-focus` | `--color-primary-6` | `--p-inputtext-focus-border-color` | `field_border_focus` |

### 2.6 状态色

| Element Plus | Naive UI | Arco Design | PrimeVue | jtUI |
|---|---|---|---|---|
| `--el-color-success` | `--n-color-success` | `--color-success-6` | `--p-green-500` | `success` |
| `--el-color-warning` | `--n-color-warning` | `--color-warning-6` | `--p-yellow-500` | `warning` |
| `--el-color-danger` | `--n-color-error` | `--color-danger-6` | `--p-red-500` | `danger` |
| `--el-color-danger-light-3` | `--n-color-error-hover` | `--color-danger-5` | `--p-red-400` | `danger_hover` |
| `--el-color-info` | `--n-color-info` | `--color-info-6` | `--p-blue-500` | `info` |

### 2.7 轨道（Slider / Gauge / ProgressBar 共用）

| Element Plus | Naive UI | Arco Design | PrimeVue | jtUI |
|---|---|---|---|---|
| `--el-slider-runway-bg-color` | `--n-rail-color` | `--color-fill-3` | `--p-slider-track-background` | `track` |
| `--el-fill-color-lighter` | `--n-rail-color-active` | `--color-fill-2` | `--p-slider-range-background` | `track_soft` |

## 3. 缺字段处理

四大库各有自己独有的 token：例如 PrimeVue 的 `--p-content-padding` 是布局 spacing，应映射到 `SpacingTokens` 而不是 `SemanticColor`。Arco 的 `--color-tooltip-bg` 是组件级 token，应该走"组件级 override"（`hui::theme::TokenOverride`）而不是注册到全局 SemanticColor。

工具链遇到表里没有的字段时：

1. 字段名带组件前缀（如 `--el-button-bg-color`）→ 不动全局 SemanticColor，作为组件级 override 输出到对应 widget 的 token_override。
2. 字段名带 layout / spacing 含义（`padding` / `margin` / `gap` / `size`）→ 输出到 SpacingTokens（V2 才扩字段）。
3. 字段名带半径（`border-radius`）→ 输出到 RadiusTokens。
4. 其它无法分类的字段 → 输出到 `unmapped.csv`，让人工评审。

## 4. 与组件级 token override 的边界

本表是"全局 token"映射 — 修改的是 dark/light snapshot 里 `SemanticColor` 字段。

组件级 token override（`hui::theme::TokenOverride`，`runtime/theme/include/hui/theme/token_override.hpp`）走另一条路：单个 widget 实例独立覆写，不影响其它 widget。Vue 组件常见的"按 prop 改色"（`<el-button color="#FF6A00">`）会被工具链翻成 `widget->set_token_override(theme::TokenOverride{}.with_accent(...))`。

## 5. 待办

- [ ] 工具链：写 `tools/css-token-mapper`（Python / Node 都行）实现本表
- [ ] 输出格式：JSON 中间格式（`ComponentSpec`）— 详见 `vue_component_ingestion_strategy.md` §10
- [ ] 验证：把 Element Plus / Naive 各跑一遍主题文件，对比生成的 SemanticColor 与人工对色后差异
