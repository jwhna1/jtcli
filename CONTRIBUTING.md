# Contributing

JTcli is a long-running native desktop project built on top of the bundled jtUI framework. We welcome focused changes that keep both layers stable.

Working principles at the current stage:

1. Stabilise module boundaries before adding feature depth.
2. New public API in jtUI must consider long-term `C++20` and future `C ABI` stability.
3. The `platform/`, render and widget layers must not leak into each other; the `src/app/` business layer should depend on `jtui::api`, never on `hui::` internals.
4. Update the relevant docs in the same change when you alter structure or build flags.

Before opening a pull request, please run at least:

```powershell
cmake --preset windows-msvc-debug
cmake --build --preset build-msvc-debug
```

If unit tests are enabled (default `-DJTCLI_BUILD_TESTS=ON`), also run them:

```powershell
ctest --preset build-msvc-debug --output-on-failure
```

If your change pulls in a new system library or third-party dependency, update `README.md`, `README.zh-CN.md`, `vcpkg.json`, and the relevant entry in `LICENSE` (Third-party attributions) in the same commit.

Commit messages should be concise; English or Chinese is fine. Sign off with your name and email so the contribution is auditable.

---

# 贡献指南

JTcli 是基于内置 jtUI 框架构建的长期演进型原生桌面项目，欢迎围绕两层架构做收敛、有焦点的改动。

当前阶段的协作原则很简单：

1. 先稳住模块边界，再补功能深度。
2. jtUI 新增公共 API 时，优先考虑 `C++20` 与未来 `C ABI` 的长期稳定性。
3. `platform/`、渲染层、widget 层不要相互穿透；`src/app/` 业务层只依赖 `jtui::api`，不直接引用 `hui::` 内部类型。
4. 大改结构或构建参数前，先在同一个 PR 里更新对应文档。

提交前建议至少完成：

```powershell
cmake --preset windows-msvc-debug
cmake --build --preset build-msvc-debug
```

若开启了单元测试（默认 `-DJTCLI_BUILD_TESTS=ON`），请一并跑通：

```powershell
ctest --preset build-msvc-debug --output-on-failure
```

如果你的改动依赖新的系统库或第三方依赖，请在同一次提交中更新 `README.md`、`README.zh-CN.md`、`vcpkg.json` 与 `LICENSE` 中 Third-party attributions 的对应条目。

提交信息保持简洁，中英文均可，并附带姓名与邮箱，方便追溯。
