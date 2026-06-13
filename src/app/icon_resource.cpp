#include "app/icon_resource.hpp"

#if defined(_WIN32)

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <objbase.h>
#include <gdiplus.h>

#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <vector>

#include "app/log.hpp"

namespace jtcli {

namespace {

// 一次性 GDI+ token。Application 启动时已经被 jtUI 初始化过 GDI+ — 但
// jtUI 的实现可能没把 token 暴露出来,我们这里用自己的 token 做最小安
// 全初始化:GdiplusStartup 是引用计数风格,多次调用没事。
struct GdiPlusBootstrap {
    ULONG_PTR token {0};
    bool ok {false};
    GdiPlusBootstrap() {
        Gdiplus::GdiplusStartupInput input;
        const Gdiplus::Status st = Gdiplus::GdiplusStartup(&token, &input, nullptr);
        ok = (st == Gdiplus::Ok);
    }
    ~GdiPlusBootstrap() {
        if (ok) Gdiplus::GdiplusShutdown(token);
    }
};

// 读取 RCDATA "APPICON_PNG" 资源裸字节。type 走 MAKEINTRESOURCEW
// 的整型 ID(RT_RCDATA),所以签名直接收 wchar_t* 而不是 LPCWSTR
// (Win32 资源 API 用同一指针支持 string 名 + 整型 ID,前者高位非 0,
// 后者高位 0)。
bool read_resource(const wchar_t* name, const wchar_t* type,
                   const std::uint8_t** data, std::size_t* size) {
    HMODULE mod = GetModuleHandleW(nullptr);
    HRSRC h = FindResourceW(mod, name, type);
    if (!h) return false;
    HGLOBAL g = LoadResource(mod, h);
    if (!g) return false;
    void* p = LockResource(g);
    DWORD sz = SizeofResource(mod, h);
    if (!p || sz == 0) return false;
    *data = static_cast<const std::uint8_t*>(p);
    *size = sz;
    return true;
}

// GDI+ Bitmap → 32bppPARGB 像素 (D2D 期望 premultiplied alpha)。
// 输出 BGRA8 顺序 + AlphaMode::Premultiplied,匹配 jtUI replay 端期待。
jtui::PixelBuffer decode_png_to_pixels() {
    static GdiPlusBootstrap bootstrap;
    if (!bootstrap.ok) {
        LOG_WARN("icon_resource: GdiplusStartup 失败,图标将走占位");
        return {};
    }

    const std::uint8_t* bytes = nullptr;
    std::size_t size = 0;
    if (!read_resource(L"APPICON_PNG",
                        reinterpret_cast<const wchar_t*>(RT_RCDATA),
                        &bytes, &size)) {
        LOG_WARN("icon_resource: 资源 APPICON_PNG 不存在");
        return {};
    }

    // GDI+ Bitmap 需要 IStream — 走 SHCreateMemStream / GlobalAlloc + CreateStreamOnHGlobal。
    // GlobalAlloc 路径无 shlwapi 依赖,选这条。
    HGLOBAL gh = GlobalAlloc(GMEM_MOVEABLE, size);
    if (!gh) return {};
    {
        void* p = GlobalLock(gh);
        if (!p) {
            GlobalFree(gh);
            return {};
        }
        std::memcpy(p, bytes, size);
        GlobalUnlock(gh);
    }
    IStream* stream = nullptr;
    if (CreateStreamOnHGlobal(gh, TRUE, &stream) != S_OK) {
        GlobalFree(gh);
        return {};
    }

    auto bitmap = std::unique_ptr<Gdiplus::Bitmap>(Gdiplus::Bitmap::FromStream(stream));
    stream->Release();  // 拥有 hg(TRUE),Release 时自己 GlobalFree
    if (!bitmap || bitmap->GetLastStatus() != Gdiplus::Ok) {
        LOG_WARN("icon_resource: GDI+ 解码 PNG 失败");
        return {};
    }

    const int w = static_cast<int>(bitmap->GetWidth());
    const int h = static_cast<int>(bitmap->GetHeight());
    if (w <= 0 || h <= 0) return {};

    jtui::PixelBuffer out = jtui::PixelBuffer::allocate(w, h, jtui::PixelFormat::BGRA8);
    out.alpha_mode = jtui::AlphaMode::Premultiplied;

    Gdiplus::BitmapData bd{};
    Gdiplus::Rect rect(0, 0, w, h);
    if (bitmap->LockBits(
            &rect, Gdiplus::ImageLockModeRead,
            PixelFormat32bppPARGB, &bd) != Gdiplus::Ok) {
        return {};
    }

    // GDI+ 32bppPARGB 内存布局是 BGRA(little-endian) + premultiplied,
    // 与 jtui::PixelFormat::BGRA8 + AlphaMode::Premultiplied 一致 — 直接 row-by-row 复制。
    auto* dst = out.data->data();
    const auto* src_base = static_cast<const std::uint8_t*>(bd.Scan0);
    for (int y = 0; y < h; ++y) {
        std::memcpy(dst + static_cast<std::ptrdiff_t>(y) * out.stride,
                    src_base + static_cast<std::ptrdiff_t>(y) * bd.Stride,
                    static_cast<std::size_t>(w) * 4U);
    }
    bitmap->UnlockBits(&bd);
    return out;
}

}  // namespace

const jtui::PixelBuffer& app_icon_pixels() {
    static std::once_flag flag;
    static jtui::PixelBuffer cached;
    std::call_once(flag, []() {
        cached = decode_png_to_pixels();
    });
    return cached;
}

}  // namespace jtcli

#else  // !_WIN32

namespace jtcli {

const jtui::PixelBuffer& app_icon_pixels() {
    static jtui::PixelBuffer empty;
    return empty;
}

}  // namespace jtcli

#endif
