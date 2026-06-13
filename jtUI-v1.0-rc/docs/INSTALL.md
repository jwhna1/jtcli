# INSTALL — Build & Deploy

> 构建、安装、打包详细指南。Build, install, packaging detailed guide.

## Requirements / 环境要求

| | minimum / 最低 | recommended / 推荐 |
|---|---|---|
| C++ compiler | clang++ 16, MSVC 19.36, GCC 12 | **clang++ 18+** or MSVC 19.40+ |
| CMake | 3.25 | 3.28+ |
| Build tool | Ninja 1.10 / Make 4.x | Ninja |
| OS for runtime | Windows 10 1903+ | Windows 11 |
| OS for development | Windows / Linux | either |

C++20 features used: concepts (limited), `std::span`, designated initializers, `std::atomic_ref`, `std::jthread` (in optional places). No modules, no coroutines.

Windows runtime needs DirectWrite + Direct2D (in-box since Win7 Platform Update / Win8+) and Media Foundation (in-box on Windows N edition needs the Media Feature Pack).

## Build matrix / 构建矩阵

### 1. Windows native (recommended) / Windows 本地构建(推荐)

Open *Visual Studio Developer PowerShell*, or run `vcvars64.bat` first.

```powershell
cmake -S . -B build -G Ninja `
      -DCMAKE_BUILD_TYPE=Release `
      -DCMAKE_CXX_COMPILER=clang++
cmake --build build --parallel
```

Artifacts:
- `build/examples/gallery/gallery.exe` — full demo
- `build/tests/hui_unit_tests.exe` — ctest target

Run gallery:

```powershell
.\build\examples\gallery\gallery.exe
```

### 2. Linux native (tests + headless build) / Linux 本地构建(单测 + 无窗口构建)

`Application::run()` returns 0 immediately on non-Win32. You can still run unit tests and verify all platform-neutral code compiles.

```bash
cmake -S . -B build -G Ninja
cmake --build build --parallel
ctest --test-dir build --output-on-failure
```

### 3. Linux → Windows cross-compile (MinGW-w64) / Linux 交叉编译到 Windows

Recommended path for CI / hands-off testing: builds a real Windows `.exe` runnable under Wine.

```bash
sudo apt install mingw-w64           # Debian/Ubuntu
# or: pacman -S mingw-w64-gcc        # Arch

cmake -S . -B build-mingw -G Ninja \
      -DCMAKE_TOOLCHAIN_FILE=cmake/toolchains/mingw-w64-x86_64.cmake \
      -DCMAKE_BUILD_TYPE=Release
cmake --build build-mingw --parallel
```

Smoke test under Wine:

```bash
WINEDEBUG=-all wine build-mingw/examples/gallery/gallery.exe
```

## CMake options / 可选项

| option | default | effect |
|---|---|---|
| `HUI_BUILD_EXAMPLES` | `ON` | Build `examples/gallery` |
| `HUI_BUILD_TESTS` | `ON` | Build `tests/unit_tests` (ctest) |
| `HUI_WARNINGS_AS_ERRORS` | `OFF` | `-Werror` / `/WX` |

To turn off both for a slim consumer build:

```cmake
set(HUI_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(HUI_BUILD_TESTS    OFF CACHE BOOL "" FORCE)
add_subdirectory(path/to/jtUI-v1.0-rc EXCLUDE_FROM_ALL)
```

## Consuming jtUI in your project / 在自己项目中接入 jtUI

### Option A — `add_subdirectory` (recommended for monorepo)

```cmake
set(HUI_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(HUI_BUILD_TESTS    OFF CACHE BOOL "" FORCE)
add_subdirectory(third_party/jtUI-v1.0-rc EXCLUDE_FROM_ALL)

add_executable(my_app src/main.cpp)
target_link_libraries(my_app PRIVATE jtui::api)

if(WIN32)
    target_compile_options(my_app PRIVATE -municode)
    target_link_options(my_app PRIVATE -municode)
    set_target_properties(my_app PROPERTIES WIN32_EXECUTABLE TRUE)
endif()
```

That's it. `jtui::api` is an INTERFACE library that brings in every `hui::*` static lib transitively. Include `"jtui/jtui.hpp"` in your source.

### Option B — Install + `find_package` (planned, v1.1)

Not yet wired. v1.0-rc is consumed via `add_subdirectory` only.

## Deploying a Windows binary / Windows 部署

`gallery.exe` (or your downstream app) is a single PE binary. Dependencies are all in-box on Windows 10+:

- `d2d1.dll`, `dwrite.dll`, `dwmapi.dll`, `gdiplus.dll` — system
- `mfplat.dll`, `mfreadwrite.dll`, `mfuuid.dll`, `winmm.dll` — system (N edition: install Media Feature Pack)
- `winhttp.dll` — system

If you cross-compiled with MinGW-w64, the `libstdc++` and `libwinpthread` runtimes are statically linked by default in our toolchain (`cmake/toolchains/mingw-w64-x86_64.cmake`), so the resulting `.exe` is fully self-contained.

To embed PNG/SVG/font resources into the binary, see the pattern in `/home/jz/longclaw_jtui/cmake/EmbedBinary.cmake` — a CMake script that hex-dumps any file into a C++ byte array and links it into the executable.

## Verifying the build / 构建验证

```bash
# unit tests (platform-neutral)
ctest --test-dir build --output-on-failure

# gallery on Windows / Wine
./build/examples/gallery/gallery.exe
```

Expected gallery startup: a 1280x800 frameless window with six tabs. Click around — Buttons section should respond instantly, Gauges should animate at 60 Hz, Video / Audio sections show "no media" placeholders unless you provided `test.mp3` / `test.mp4` at the repo root.

## Troubleshooting / 常见问题

**Linker error `undefined reference to GlobalMemoryStatusEx` / `WinHttpOpen` etc.** — You're linking jtUI on Windows but missing system libs. The framework's CMake links `user32`, `gdi32`, `gdiplus`, `dwmapi`, `d2d1`, `dwrite`, `winmm` automatically; if your downstream app uses Win32 APIs directly add them yourself.

**`CreateBitmap` returns black PNG with transparent edges / 透明区显示成黑** — Set `PixelBuffer::alpha_mode = AlphaMode::Premultiplied` and pre-multiply your RGB by alpha in the loader. Default `Ignore` is for video frames where alpha bytes are padding.

**`Application::run()` returns 0 immediately on Linux** — Expected. v1.0 has no Linux GUI backend. Use the build for CI / headless tests only.

**`std::thread` UAF on window close** — Don't use raw `std::thread().detach()` for HTTP work. Use `app.run_async(work, completion)` — the Application destructor waits for in-flight workers.

**Chinese characters in TitleBar render as blocks / 中文显示成方块** — DirectWrite needs a CJK font. Install one of: *Microsoft YaHei*, *Source Han Sans*, *HarmonyOS Sans SC*. The renderer uses a fallback chain documented in `runtime/app/src/application.cpp`.
