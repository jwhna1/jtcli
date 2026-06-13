#include "app/native/file_icons.hpp"

#include <cstdint>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shellapi.h>
#endif

namespace jtcli {

#if defined(_WIN32)

namespace {

// 把 HICON 解码到 BGRA buffer 填进 jtui::PixelBuffer。
// 返回 false 表示读不出来(罕见,SHGetFileInfo 全失败时;成功路径下 GetDIBits
// 应总能给出 32-bit BGRA)。
//
// 32-bit icon (Vista+ 默认): hbmColor 已经是带 alpha 的 BGRA,GetDIBits 读出
// 来直接可用。某些极老的 16×16 .ico 资源仍是 24-bit + 1-bit AND mask(hbmMask),
// 此时 BGRA buffer 的 alpha byte 全 0,需要用 mask 合成 — 我们检测全 0 触发
// fallback 路径。
bool fill_pixel_buffer_from_hicon(HICON h_icon, jtui::PixelBuffer& out) {
    if (h_icon == nullptr) return false;

    ICONINFO ii{};
    if (!GetIconInfo(h_icon, &ii)) return false;
    HBITMAP hbm_color = ii.hbmColor;
    HBITMAP hbm_mask  = ii.hbmMask;

    BITMAP bmp{};
    if (hbm_color == nullptr
        || GetObjectW(hbm_color, sizeof(bmp), &bmp) == 0
        || bmp.bmWidth <= 0 || bmp.bmHeight <= 0) {
        if (hbm_color != nullptr) DeleteObject(hbm_color);
        if (hbm_mask  != nullptr) DeleteObject(hbm_mask);
        return false;
    }

    const int w = bmp.bmWidth;
    const int h = bmp.bmHeight;
    const int stride = w * 4;
    const std::size_t pixels_total = static_cast<std::size_t>(w) * static_cast<std::size_t>(h);

    out = jtui::PixelBuffer::allocate(w, h, jtui::PixelFormat::BGRA8);
    out.alpha_mode = jtui::AlphaMode::Premultiplied;
    if (!out.data) {
        DeleteObject(hbm_color);
        if (hbm_mask != nullptr) DeleteObject(hbm_mask);
        return false;
    }
    auto& buf = *out.data;

    HDC hdc = GetDC(nullptr);
    BITMAPINFO bi{};
    bi.bmiHeader.biSize        = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth       = w;
    bi.bmiHeader.biHeight      = -h;  // top-down DIB:扫描行从顶到底
    bi.bmiHeader.biPlanes      = 1;
    bi.bmiHeader.biBitCount    = 32;
    bi.bmiHeader.biCompression = BI_RGB;

    GetDIBits(hdc, hbm_color, 0, static_cast<UINT>(h),
               buf.data(), &bi, DIB_RGB_COLORS);

    // 检测 alpha 是否真有效。有效:32-bit ARGB icon 走主路径。无效:全 0 →
    // 24-bit + mask 老格式,用 hbmMask 合成 alpha。
    bool has_alpha = false;
    for (std::size_t i = 0; i < pixels_total; ++i) {
        if (buf[i * 4 + 3] != 0) { has_alpha = true; break; }
    }

    if (!has_alpha && hbm_mask != nullptr) {
        // mask 是 1-bpp DDB,GetDIBits 32-bit 解出来:每像素 BGRA = (0,0,0,0)
        // 表示透明位置(原 mask 1=透明),(255,255,255,0) 表示不透明。
        std::vector<std::uint8_t> mask_buf(static_cast<std::size_t>(stride) *
                                            static_cast<std::size_t>(h));
        BITMAPINFO mbi{};
        mbi.bmiHeader.biSize        = sizeof(BITMAPINFOHEADER);
        mbi.bmiHeader.biWidth       = w;
        mbi.bmiHeader.biHeight      = -h;
        mbi.bmiHeader.biPlanes      = 1;
        mbi.bmiHeader.biBitCount    = 32;
        mbi.bmiHeader.biCompression = BI_RGB;
        GetDIBits(hdc, hbm_mask, 0, static_cast<UINT>(h),
                   mask_buf.data(), &mbi, DIB_RGB_COLORS);
        for (std::size_t i = 0; i < pixels_total; ++i) {
            // mask 像素的 B(LSB) 是判定位:255=透明,0=不透明
            buf[i * 4 + 3] = mask_buf[i * 4] != 0 ? 0 : 255;
        }
    }

    // 预乘 alpha — D2D 期望 PREMULTIPLIED。jtui PixelBuffer 标了
    // AlphaMode::Premultiplied,replay 端 CreateBitmap 走对应模式,但
    // 像素数据本身需要预乘。
    for (std::size_t i = 0; i < pixels_total; ++i) {
        const std::uint8_t a = buf[i * 4 + 3];
        if (a == 255 || a == 0) continue;  // 边界值不需要乘
        const float af = static_cast<float>(a) / 255.0F;
        buf[i * 4 + 0] = static_cast<std::uint8_t>(buf[i * 4 + 0] * af);
        buf[i * 4 + 1] = static_cast<std::uint8_t>(buf[i * 4 + 1] * af);
        buf[i * 4 + 2] = static_cast<std::uint8_t>(buf[i * 4 + 2] * af);
    }

    ReleaseDC(nullptr, hdc);
    DeleteObject(hbm_color);
    if (hbm_mask != nullptr) DeleteObject(hbm_mask);
    return true;
}

// 进程级缓存。一台机器系统图标不变,缓存命中率极高(同 ext 第二次后零成本)。
// 全局 mutex 保护 — paint 在 UI 线程,但理论上多线程也不撞。
std::mutex& cache_mutex() {
    static std::mutex m;
    return m;
}

jtui::PixelBuffer& folder_buffer() {
    static jtui::PixelBuffer pb;
    return pb;
}

bool& folder_inited() {
    static bool b = false;
    return b;
}

std::unordered_map<std::string, jtui::PixelBuffer>& file_cache() {
    static std::unordered_map<std::string, jtui::PixelBuffer> m;
    return m;
}

}  // namespace

bool native_file_icons_available() noexcept {
    return true;
}

const jtui::PixelBuffer* native_folder_icon() {
    std::lock_guard<std::mutex> lk(cache_mutex());
    if (!folder_inited()) {
        folder_inited() = true;
        SHFILEINFOW info{};
        const DWORD_PTR rc = SHGetFileInfoW(
            L"folder", FILE_ATTRIBUTE_DIRECTORY,
            &info, sizeof(info),
            SHGFI_USEFILEATTRIBUTES | SHGFI_ICON | SHGFI_SMALLICON);
        if (rc != 0 && info.hIcon != nullptr) {
            fill_pixel_buffer_from_hicon(info.hIcon, folder_buffer());
            DestroyIcon(info.hIcon);
        }
    }
    return folder_buffer().empty() ? nullptr : &folder_buffer();
}

const jtui::PixelBuffer*
native_file_icon_for_ext(const std::string& ext_lc) {
    std::lock_guard<std::mutex> lk(cache_mutex());
    auto& cache = file_cache();
    auto it = cache.find(ext_lc);
    if (it != cache.end()) {
        return it->second.empty() ? nullptr : &it->second;
    }

    // dummy filename: "x.ext"。空 ext 用 "x" — SHGetFileInfo 会回落到通用
    // "未知文件"图标(Windows 默认白纸)。ASCII 范围 ext 直接 widening 即可,
    // 我们的 ext 来自 file_browser 已经小写化的扩展名,不会有 multi-byte。
    std::wstring fake = L"x";
    if (!ext_lc.empty()) {
        fake.push_back(L'.');
        for (char c : ext_lc) fake.push_back(static_cast<wchar_t>(c));
    }

    jtui::PixelBuffer pb;
    SHFILEINFOW info{};
    const DWORD_PTR rc = SHGetFileInfoW(
        fake.c_str(), FILE_ATTRIBUTE_NORMAL,
        &info, sizeof(info),
        SHGFI_USEFILEATTRIBUTES | SHGFI_ICON | SHGFI_SMALLICON);
    if (rc != 0 && info.hIcon != nullptr) {
        fill_pixel_buffer_from_hicon(info.hIcon, pb);
        DestroyIcon(info.hIcon);
    }
    auto inserted = cache.emplace(ext_lc, std::move(pb));
    return inserted.first->second.empty() ? nullptr : &inserted.first->second;
}

#else  // !_WIN32

bool native_file_icons_available() noexcept { return false; }
const jtui::PixelBuffer* native_folder_icon() { return nullptr; }
const jtui::PixelBuffer* native_file_icon_for_ext(const std::string&) {
    return nullptr;
}

#endif

}  // namespace jtcli
