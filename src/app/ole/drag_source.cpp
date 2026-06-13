#include "app/ole/drag_source.hpp"

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <objidl.h>
#include <ole2.h>
#include <shlobj.h>      // FILEGROUPDESCRIPTORW / CFSTR_*
#include <shlwapi.h>     // SHCreateMemStream(未用,留个 fallback hint)
#endif

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <utility>

#include "app/log.hpp"
#include "app/session.hpp"
#include "app/ssh/session.hpp"
#include "jtui/jtui.hpp"

// jtcli OLE 拖出下载实现 — 4 个 IUnknown 派生类一并放本 TU,匿名 namespace
// 隐藏外部。仅 _WIN32 编译;非 Win 平台 start_drag_out_virtual_files 返
// false fallback。
//
// 协议要点:
//   - DoDragDrop(pDataObj, pDropSource, OKEffects, &dwEffect) 是 modal 调用,
//     UI 线程被它泵 message,DoDragDrop 内调 pDropSource->QueryContinueDrag
//     轮询 mouse / ESC 状态决定 continue / drop / cancel。
//   - 落到 Explorer 后,shell 调 pDataObj->EnumFormatEtc 看支持哪些格式 →
//     选 CFSTR_FILEDESCRIPTORW 拿元数据 → 按 lindex 调 GetData CFSTR_FILECONTENTS
//     拿 IStream → 反复 Read 直到 EOF → CreateFile 写本地。
//   - IStream 由 IDataObject GetData 工厂新建,引用计数独立;shell Release 才析构。
//
// 跟 jtcli 现有架构对齐:
//   - IStream::Read 调 SftpReadHandle::read → 副 transport,跟 §3.16 物理隔离主连接
//   - shared_ptr<Session> 沿 IDataObject → IStream 链路保持远端会话活着,
//     直到所有 stream 释放(shell 端可能延迟读取,DoDragDrop 早就返回了)
//
// 不实现:
//   - SetData / GetCanonicalFormatEtc / DAdvise — 拖出场景 shell 不要求
//   - IStream Write / SetSize — 只读流
//   - IStream Seek 任意位置 — 只支持 SEEK_CUR=0(查询当前位置),其它 E_NOTIMPL,
//     shell 拖出场景仅顺序读,seek 不路径必须

namespace jtcli {

#if !defined(_WIN32)

bool start_drag_out_virtual_files(std::shared_ptr<Session>,
                                    std::vector<VirtualFileSpec>) {
    return false;
}

}  // namespace jtcli

#else  // _WIN32

namespace {

// UTF-8 → UTF-16 wstring,跟 file_browser.hpp 同款。失败返空 string。
std::wstring utf8_to_utf16(const std::string& s) {
    if (s.empty()) return {};
    const int needed = MultiByteToWideChar(CP_UTF8, 0, s.c_str(),
                                            static_cast<int>(s.size()),
                                            nullptr, 0);
    if (needed <= 0) return {};
    std::wstring w(static_cast<std::size_t>(needed), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(),
                         static_cast<int>(s.size()),
                         w.data(), needed);
    return w;
}

// 把 "a/b/c" 形式的 UTF-8 路径里的 '/' 替换成 '\\',再转 UTF-16。FILEDESCRIPTORW
// 的 cFileName 要 Win 风格反斜杠,Explorer 自动建中间子目录靠这个。
std::wstring to_shell_relative_w(const std::string& path_utf8) {
    std::string tmp = path_utf8;
    for (char& ch : tmp) {
        if (ch == '/') ch = '\\';
    }
    return utf8_to_utf16(tmp);
}

// ============================================================
// RemoteFileStream — IStream 实现,Read 走 SftpReadHandle
// ============================================================
// 给每个 RemoteFileStream 分配自增 id,LOG 里能把多个并发 stream 的 Read/Stat
// 调用区分开。诊断完可删。
std::atomic<std::uint64_t> g_stream_seq{0};

// 把 wstring leaf 转 UTF-8 给 LOG_INFO 用。fallback 空串 — 仅诊断用,
// 不需要严格正确性。
std::string narrow_for_log_(const std::wstring& w) {
    if (w.empty()) return {};
    const int needed = WideCharToMultiByte(CP_UTF8, 0, w.c_str(),
                                            static_cast<int>(w.size()),
                                            nullptr, 0, nullptr, nullptr);
    if (needed <= 0) return {};
    std::string out(static_cast<std::size_t>(needed), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(),
                         static_cast<int>(w.size()),
                         out.data(), needed, nullptr, nullptr);
    return out;
}

class RemoteFileStream final : public IStream {
public:
    // session shared_ptr by value,保活到 stream 析构。reader 是 unique_ptr,
    // 析构关 libssh2 handle(走 t_resource_mu)。
    RemoteFileStream(std::shared_ptr<Session> session,
                      std::unique_ptr<SftpReadHandle> reader,
                      std::wstring leaf_for_stat) noexcept
        : ref_(1), session_(std::move(session)),
          reader_(std::move(reader)),
          leaf_(std::move(leaf_for_stat)),
          stream_id_(g_stream_seq.fetch_add(1, std::memory_order_relaxed)) {
        const std::uint64_t sz = reader_ ? reader_->size() : 0;
        LOG_INFO(std::string{"RemoteFileStream ctor: sid="}
                  + std::to_string(stream_id_)
                  + " leaf=" + narrow_for_log_(leaf_)
                  + " size=" + std::to_string(sz));
    }

    // ---- IUnknown ----
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (ppv == nullptr) return E_POINTER;
        *ppv = nullptr;
        if (riid == IID_IUnknown || riid == IID_ISequentialStream
            || riid == IID_IStream) {
            *ppv = static_cast<IStream*>(this);
            AddRef();
            return S_OK;
        }
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override {
        return static_cast<ULONG>(InterlockedIncrement(&ref_));
    }
    ULONG STDMETHODCALLTYPE Release() override {
        const LONG n = InterlockedDecrement(&ref_);
        if (n == 0) delete this;
        return static_cast<ULONG>(n);
    }

    // ---- ISequentialStream ----
    HRESULT STDMETHODCALLTYPE Read(void* pv, ULONG cb, ULONG* pcbRead) override {
        if (pcbRead != nullptr) *pcbRead = 0;
        if (pv == nullptr) {
            LOG_INFO(std::string{"RemoteFileStream::Read sid="}
                      + std::to_string(stream_id_)
                      + " pv=null cb=" + std::to_string(cb)
                      + " -> STG_E_INVALIDPOINTER");
            return STG_E_INVALIDPOINTER;
        }
        if (cb == 0) {
            LOG_INFO(std::string{"RemoteFileStream::Read sid="}
                      + std::to_string(stream_id_)
                      + " cb=0 -> S_OK");
            return S_OK;
        }
        if (!reader_) {
            LOG_INFO(std::string{"RemoteFileStream::Read sid="}
                      + std::to_string(stream_id_)
                      + " reader=null -> E_FAIL");
            return E_FAIL;
        }

        // SftpReadHandle::read 一次最多返 cb,shell 期望"读够 cb 或 EOF",
        // 这里循环喂直到填满或 hit EOF。EOF 时返 S_FALSE(IStream::Read 规约
        // 文档:S_FALSE 表示读到的字节 < cb,典型用于 EOF)。
        ULONG total = 0;
        int chunks = 0;
        while (total < cb) {
            const std::int64_t got = reader_->read(
                static_cast<char*>(pv) + total,
                static_cast<std::size_t>(cb - total));
            ++chunks;
            if (got < 0) {
                if (pcbRead != nullptr) *pcbRead = total;
                LOG_INFO(std::string{"RemoteFileStream::Read sid="}
                          + std::to_string(stream_id_)
                          + " cb=" + std::to_string(cb)
                          + " total=" + std::to_string(total)
                          + " chunks=" + std::to_string(chunks)
                          + " sftp_read<0 -> E_FAIL pos=" + std::to_string(pos_));
                return E_FAIL;
            }
            if (got == 0) {
                // EOF
                if (pcbRead != nullptr) *pcbRead = total;
                pos_ += total;
                LOG_INFO(std::string{"RemoteFileStream::Read sid="}
                          + std::to_string(stream_id_)
                          + " cb=" + std::to_string(cb)
                          + " total=" + std::to_string(total)
                          + " chunks=" + std::to_string(chunks)
                          + " EOF -> " + ((total < cb) ? "S_FALSE" : "S_OK")
                          + " new_pos=" + std::to_string(pos_));
                return (total < cb) ? S_FALSE : S_OK;
            }
            total += static_cast<ULONG>(got);
        }
        if (pcbRead != nullptr) *pcbRead = total;
        pos_ += total;
        LOG_INFO(std::string{"RemoteFileStream::Read sid="}
                  + std::to_string(stream_id_)
                  + " cb=" + std::to_string(cb)
                  + " total=" + std::to_string(total)
                  + " chunks=" + std::to_string(chunks)
                  + " -> S_OK new_pos=" + std::to_string(pos_));
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE Write(const void*, ULONG, ULONG*) override {
        return STG_E_ACCESSDENIED;
    }

    // ---- IStream ----
    HRESULT STDMETHODCALLTYPE Seek(LARGE_INTEGER dlibMove, DWORD dwOrigin,
                                    ULARGE_INTEGER* plibNewPosition) override {
        // 只支持 SEEK_CUR + 0 偏移(等于查询当前位置)— shell 偶尔会用这个
        // 来获取 stream 已读字节数。其它 seek 拒绝,标 stream 为顺序流。
        if (dwOrigin == STREAM_SEEK_CUR && dlibMove.QuadPart == 0) {
            if (plibNewPosition != nullptr) {
                plibNewPosition->QuadPart = pos_;
            }
            LOG_INFO(std::string{"RemoteFileStream::Seek sid="}
                      + std::to_string(stream_id_)
                      + " CUR/0 -> pos=" + std::to_string(pos_));
            return S_OK;
        }
        LOG_INFO(std::string{"RemoteFileStream::Seek sid="}
                  + std::to_string(stream_id_)
                  + " origin=" + std::to_string(dwOrigin)
                  + " move=" + std::to_string(dlibMove.QuadPart)
                  + " -> E_NOTIMPL");
        return E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE SetSize(ULARGE_INTEGER) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE CopyTo(IStream*, ULARGE_INTEGER,
                                      ULARGE_INTEGER*, ULARGE_INTEGER*) override {
        return E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE Commit(DWORD) override { return S_OK; }  // 只读流 nop
    HRESULT STDMETHODCALLTYPE Revert() override { return S_OK; }
    HRESULT STDMETHODCALLTYPE LockRegion(ULARGE_INTEGER, ULARGE_INTEGER, DWORD) override {
        return STG_E_INVALIDFUNCTION;
    }
    HRESULT STDMETHODCALLTYPE UnlockRegion(ULARGE_INTEGER, ULARGE_INTEGER, DWORD) override {
        return STG_E_INVALIDFUNCTION;
    }
    HRESULT STDMETHODCALLTYPE Stat(STATSTG* pstatstg, DWORD grfStatFlag) override {
        if (pstatstg == nullptr) return STG_E_INVALIDPOINTER;
        std::memset(pstatstg, 0, sizeof(*pstatstg));
        if (!(grfStatFlag & STATFLAG_NONAME)) {
            // 复制 leaf 名(shell 可能用作 hint)。CoTaskMemAlloc 分配,shell
            // 端 Release 自己释放。
            const std::size_t len = leaf_.size() + 1;
            auto* mem = static_cast<wchar_t*>(
                CoTaskMemAlloc(len * sizeof(wchar_t)));
            if (mem != nullptr) {
                std::memcpy(mem, leaf_.c_str(), len * sizeof(wchar_t));
                pstatstg->pwcsName = mem;
            }
        }
        pstatstg->type = STGTY_STREAM;
        const std::uint64_t sz = reader_ ? reader_->size() : 0;
        pstatstg->cbSize.QuadPart = static_cast<ULONGLONG>(sz);
        pstatstg->grfMode = STGM_READ;
        LOG_INFO(std::string{"RemoteFileStream::Stat sid="}
                  + std::to_string(stream_id_)
                  + " flag=" + std::to_string(grfStatFlag)
                  + " cbSize=" + std::to_string(sz));
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE Clone(IStream**) override { return E_NOTIMPL; }

private:
    ~RemoteFileStream() noexcept {
        try {
            LOG_INFO(std::string{"RemoteFileStream dtor: sid="}
                      + std::to_string(stream_id_)
                      + " leaf=" + narrow_for_log_(leaf_)
                      + " final_pos=" + std::to_string(pos_));
        } catch (...) {
            // dtor 在 Release() 里 delete this 调,任何线程都可能进来;
            // log 拼接抛 bad_alloc 也不能让 terminate,吞掉即可。
        }
    }

    LONG ref_;
    std::shared_ptr<Session> session_;
    std::unique_ptr<SftpReadHandle> reader_;
    std::wstring leaf_;
    std::uint64_t pos_ {0};
    std::uint64_t stream_id_ {0};
};

// ============================================================
// FormatEnumerator — IEnumFORMATETC 实现
// ============================================================
class FormatEnumerator final : public IEnumFORMATETC {
public:
    FormatEnumerator(std::vector<FORMATETC> formats, std::size_t pos = 0) noexcept
        : ref_(1), formats_(std::move(formats)), pos_(pos) {}

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (ppv == nullptr) return E_POINTER;
        *ppv = nullptr;
        if (riid == IID_IUnknown || riid == IID_IEnumFORMATETC) {
            *ppv = static_cast<IEnumFORMATETC*>(this);
            AddRef();
            return S_OK;
        }
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override {
        return static_cast<ULONG>(InterlockedIncrement(&ref_));
    }
    ULONG STDMETHODCALLTYPE Release() override {
        const LONG n = InterlockedDecrement(&ref_);
        if (n == 0) delete this;
        return static_cast<ULONG>(n);
    }

    HRESULT STDMETHODCALLTYPE Next(ULONG celt, FORMATETC* rgelt,
                                    ULONG* pceltFetched) override {
        if (rgelt == nullptr) return E_POINTER;
        ULONG fetched = 0;
        while (fetched < celt && pos_ < formats_.size()) {
            rgelt[fetched] = formats_[pos_];
            ++pos_;
            ++fetched;
        }
        if (pceltFetched != nullptr) *pceltFetched = fetched;
        return (fetched == celt) ? S_OK : S_FALSE;
    }
    HRESULT STDMETHODCALLTYPE Skip(ULONG celt) override {
        if (pos_ + celt > formats_.size()) {
            pos_ = formats_.size();
            return S_FALSE;
        }
        pos_ += celt;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE Reset() override { pos_ = 0; return S_OK; }
    HRESULT STDMETHODCALLTYPE Clone(IEnumFORMATETC** ppenum) override {
        if (ppenum == nullptr) return E_POINTER;
        *ppenum = new (std::nothrow) FormatEnumerator(formats_, pos_);
        return (*ppenum != nullptr) ? S_OK : E_OUTOFMEMORY;
    }

private:
    ~FormatEnumerator() noexcept = default;
    LONG ref_;
    std::vector<FORMATETC> formats_;
    std::size_t pos_;
};

// ============================================================
// VirtualFileDataObject — IDataObject 实现
// ============================================================
class VirtualFileDataObject final : public IDataObject {
public:
    VirtualFileDataObject(std::shared_ptr<Session> session,
                            std::vector<VirtualFileSpec> files) noexcept
        : ref_(1), session_(std::move(session)), files_(std::move(files)) {
        // 三个 clipboard format 注册一次。CFSTR_* 是 shell32 提供的字符串
        // 常量,RegisterClipboardFormat 返回对应的 CLIPFORMAT 编号。
        // 注意 SDK 怪癖:CFSTR_FILEDESCRIPTORW / CFSTR_FILECONTENTS 等宏
        // 本身解开是 const char[] (字面 "FileGroupDescriptorW" 等),不是
        // 宽字符串 — 这是 MS 历史遗留(format 名本来就 ASCII-only)。所
        // 以必须调 RegisterClipboardFormatA,W 版本会编译失败 C2664。
        cf_descriptor_ = RegisterClipboardFormatA(CFSTR_FILEDESCRIPTORW);
        cf_contents_   = RegisterClipboardFormatA(CFSTR_FILECONTENTS);
        cf_perform_    = RegisterClipboardFormatA(CFSTR_PERFORMEDDROPEFFECT);
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (ppv == nullptr) return E_POINTER;
        *ppv = nullptr;
        if (riid == IID_IUnknown || riid == IID_IDataObject) {
            *ppv = static_cast<IDataObject*>(this);
            AddRef();
            return S_OK;
        }
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override {
        return static_cast<ULONG>(InterlockedIncrement(&ref_));
    }
    ULONG STDMETHODCALLTYPE Release() override {
        const LONG n = InterlockedDecrement(&ref_);
        if (n == 0) delete this;
        return static_cast<ULONG>(n);
    }

    // ---- IDataObject ----
    HRESULT STDMETHODCALLTYPE GetData(FORMATETC* fmt, STGMEDIUM* med) override {
        if (fmt == nullptr || med == nullptr) return DV_E_FORMATETC;
        std::memset(med, 0, sizeof(*med));

        if (fmt->cfFormat == cf_descriptor_
            && (fmt->tymed & TYMED_HGLOBAL)
            && fmt->dwAspect == DVASPECT_CONTENT) {
            return get_descriptor_(med);
        }
        if (fmt->cfFormat == cf_contents_
            && (fmt->tymed & TYMED_ISTREAM)
            && fmt->dwAspect == DVASPECT_CONTENT) {
            return get_contents_(fmt->lindex, med);
        }
        return DV_E_FORMATETC;
    }

    HRESULT STDMETHODCALLTYPE GetDataHere(FORMATETC*, STGMEDIUM*) override {
        return E_NOTIMPL;  // 拖出场景不需要
    }
    HRESULT STDMETHODCALLTYPE QueryGetData(FORMATETC* fmt) override {
        if (fmt == nullptr) return DV_E_FORMATETC;
        if (fmt->dwAspect != DVASPECT_CONTENT) return DV_E_DVASPECT;
        if (fmt->cfFormat == cf_descriptor_ && (fmt->tymed & TYMED_HGLOBAL)) return S_OK;
        if (fmt->cfFormat == cf_contents_   && (fmt->tymed & TYMED_ISTREAM)) return S_OK;
        return DV_E_FORMATETC;
    }
    HRESULT STDMETHODCALLTYPE GetCanonicalFormatEtc(FORMATETC*, FORMATETC* out) override {
        if (out != nullptr) std::memset(out, 0, sizeof(*out));
        return DATA_S_SAMEFORMATETC;
    }
    HRESULT STDMETHODCALLTYPE SetData(FORMATETC* fmt, STGMEDIUM* med, BOOL release) override {
        // PERFORMEDDROPEFFECT shell 端写回告诉我们 drop 结果。HGLOBAL 含 DWORD
        // dropeffect。这里不持仓也不行动,接受即可。
        if (fmt != nullptr && fmt->cfFormat == cf_perform_) {
            if (release && med != nullptr) ReleaseStgMedium(med);
            return S_OK;
        }
        return E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE EnumFormatEtc(DWORD dir, IEnumFORMATETC** out) override {
        if (out == nullptr) return E_POINTER;
        *out = nullptr;
        if (dir != DATADIR_GET) return E_NOTIMPL;
        std::vector<FORMATETC> formats;
        formats.reserve(2);
        formats.push_back(make_fmt_(cf_descriptor_, TYMED_HGLOBAL, -1));
        formats.push_back(make_fmt_(cf_contents_,   TYMED_ISTREAM, 0));
        *out = new (std::nothrow) FormatEnumerator(std::move(formats));
        return (*out != nullptr) ? S_OK : E_OUTOFMEMORY;
    }
    HRESULT STDMETHODCALLTYPE DAdvise(FORMATETC*, DWORD, IAdviseSink*, DWORD*) override {
        return OLE_E_ADVISENOTSUPPORTED;
    }
    HRESULT STDMETHODCALLTYPE DUnadvise(DWORD) override {
        return OLE_E_ADVISENOTSUPPORTED;
    }
    HRESULT STDMETHODCALLTYPE EnumDAdvise(IEnumSTATDATA**) override {
        return OLE_E_ADVISENOTSUPPORTED;
    }

private:
    ~VirtualFileDataObject() noexcept = default;

    HRESULT get_descriptor_(STGMEDIUM* med) {
        // FILEGROUPDESCRIPTORW + 后续 N 个 FILEDESCRIPTORW。HGLOBAL 分配,
        // shell 端 ReleaseStgMedium 自动 GlobalFree。
        const std::size_t n = files_.size();
        const std::size_t bytes = sizeof(FILEGROUPDESCRIPTORW)
            + (n > 0 ? (n - 1) * sizeof(FILEDESCRIPTORW) : 0);
        HGLOBAL hg = GlobalAlloc(GHND, bytes);
        if (hg == nullptr) return STG_E_MEDIUMFULL;
        auto* fgd = static_cast<FILEGROUPDESCRIPTORW*>(GlobalLock(hg));
        if (fgd == nullptr) { GlobalFree(hg); return STG_E_MEDIUMFULL; }
        fgd->cItems = static_cast<UINT>(n);
        for (std::size_t i = 0; i < n; ++i) {
            FILEDESCRIPTORW& fd = fgd->fgd[i];
            std::memset(&fd, 0, sizeof(fd));
            const std::wstring w = to_shell_relative_w(files_[i].display_path_utf8);
            // MAX_PATH-1 truncate(留 NUL),deep nested 路径会丢内容 — P2 期限制。
            const std::size_t copy_n = std::min<std::size_t>(w.size(), MAX_PATH - 1);
            std::memcpy(fd.cFileName, w.c_str(), copy_n * sizeof(wchar_t));
            fd.cFileName[copy_n] = L'\0';
            const std::uint64_t sz = files_[i].size;
            fd.nFileSizeLow  = static_cast<DWORD>(sz & 0xFFFFFFFFULL);
            fd.nFileSizeHigh = static_cast<DWORD>(sz >> 32);
            fd.dwFlags = FD_UNICODE | FD_PROGRESSUI;
            if (sz > 0) fd.dwFlags |= FD_FILESIZE;
        }
        GlobalUnlock(hg);
        med->tymed = TYMED_HGLOBAL;
        med->hGlobal = hg;
        med->pUnkForRelease = nullptr;
        return S_OK;
    }

    HRESULT get_contents_(LONG lindex, STGMEDIUM* med) {
        if (lindex < 0 || static_cast<std::size_t>(lindex) >= files_.size()) {
            LOG_ERROR(std::string{"drag_out: GetData CONTENTS lindex out of range: "}
                       + std::to_string(lindex)
                       + " files=" + std::to_string(files_.size()));
            return DV_E_LINDEX;
        }
        const VirtualFileSpec& spec = files_[static_cast<std::size_t>(lindex)];
        if (!session_) {
            LOG_ERROR(std::string{"drag_out: GetData CONTENTS session=null lindex="}
                       + std::to_string(lindex));
            return E_FAIL;
        }
        LOG_INFO(std::string{"drag_out: GetData CONTENTS lindex="}
                  + std::to_string(lindex)
                  + " path=" + spec.remote_path_utf8
                  + " spec_size=" + std::to_string(spec.size));
        auto reader = session_->ssh().sftp_open_read(spec.remote_path_utf8);
        if (!reader) {
            LOG_ERROR(std::string{"drag_out: sftp_open_read failed: "}
                       + spec.remote_path_utf8);
            return E_FAIL;
        }
        LOG_INFO(std::string{"drag_out: sftp_open_read OK lindex="}
                  + std::to_string(lindex)
                  + " path=" + spec.remote_path_utf8
                  + " fstat_size=" + std::to_string(reader->size()));
        // leaf 名给 IStream::Stat 用 — shell 偶尔会显示
        std::wstring leaf_w = utf8_to_utf16(spec.display_path_utf8);
        const auto slash = leaf_w.find_last_of(L"\\/");
        if (slash != std::wstring::npos) leaf_w = leaf_w.substr(slash + 1);

        auto* stream = new (std::nothrow) RemoteFileStream(
            session_, std::move(reader), std::move(leaf_w));
        if (stream == nullptr) return E_OUTOFMEMORY;
        med->tymed = TYMED_ISTREAM;
        med->pstm = stream;
        med->pUnkForRelease = nullptr;
        return S_OK;
    }

    static FORMATETC make_fmt_(CLIPFORMAT cf, DWORD tymed, LONG lindex) {
        FORMATETC fe{};
        fe.cfFormat = cf;
        fe.ptd = nullptr;
        fe.dwAspect = DVASPECT_CONTENT;
        fe.lindex = lindex;
        fe.tymed = tymed;
        return fe;
    }

    LONG ref_;
    std::shared_ptr<Session> session_;
    std::vector<VirtualFileSpec> files_;
    CLIPFORMAT cf_descriptor_ {0};
    CLIPFORMAT cf_contents_   {0};
    CLIPFORMAT cf_perform_    {0};
};

// ============================================================
// SimpleDropSource — IDropSource 实现
// ============================================================
class SimpleDropSource final : public IDropSource {
public:
    SimpleDropSource() noexcept : ref_(1) {}

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (ppv == nullptr) return E_POINTER;
        *ppv = nullptr;
        if (riid == IID_IUnknown || riid == IID_IDropSource) {
            *ppv = static_cast<IDropSource*>(this);
            AddRef();
            return S_OK;
        }
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override {
        return static_cast<ULONG>(InterlockedIncrement(&ref_));
    }
    ULONG STDMETHODCALLTYPE Release() override {
        const LONG n = InterlockedDecrement(&ref_);
        if (n == 0) delete this;
        return static_cast<ULONG>(n);
    }

    HRESULT STDMETHODCALLTYPE QueryContinueDrag(BOOL escapePressed,
                                                  DWORD keyState) override {
        if (escapePressed) return DRAGDROP_S_CANCEL;
        // 用户松开左键 → drop。中键 / 右键拖出 jtcli 不支持,左键状态消失即结束。
        if (!(keyState & MK_LBUTTON)) return DRAGDROP_S_DROP;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE GiveFeedback(DWORD) override {
        // 让 shell 用默认 cursor(箭头 + 复制角标 / 禁止圆圈等),不自绘。
        return DRAGDROP_S_USEDEFAULTCURSORS;
    }

private:
    ~SimpleDropSource() noexcept = default;
    LONG ref_;
};

}  // anonymous namespace

bool start_drag_out_virtual_files(std::shared_ptr<Session> session,
                                    std::vector<VirtualFileSpec> files) {
    if (!session || files.empty()) return false;

    auto* data_obj = new (std::nothrow) VirtualFileDataObject(
        std::move(session), std::move(files));
    if (data_obj == nullptr) return false;
    auto* drop_src = new (std::nothrow) SimpleDropSource();
    if (drop_src == nullptr) {
        data_obj->Release();
        return false;
    }

    // DoDragDrop 是 Win32 主动接管的 modal,16+s 期间 ole 拦截 LBUTTONUP 不给
    // 我们 wndproc,且 modal 内仍有 WM_TIMER / WM_PAINT 漏进来可能触发 widget
    // 树重建。如果不先清,残留的 hovered/pressed widget 指针在 modal 期间会变
    // 悬空,modal 返回后第一个 WM_MOUSEMOVE 走 dispatch_pointer_move 触碰悬
    // 空 vtable,在 propagate_subtree_dirty 的 dynamic_cast 处 UAF terminate
    // (实测 jtcli-crash-20260514-034229.dmp 重现路径)。
    if (auto* app = jtui::Application::instance()) {
        for (const auto& win : app->windows()) {
            if (win) win->reset_pointer_state(true);
        }
    }

    DWORD effect = 0;
    const HRESULT hr = DoDragDrop(data_obj, drop_src,
                                    DROPEFFECT_COPY,
                                    &effect);
    // DoDragDrop 返回后,我们对 data_obj / drop_src 的 ref 仍持有(ctor=1);
    // shell 端有自己的 AddRef/Release,各自归零才会真正 delete。这里 Release
    // 掉我们这一份就行。Shell 已 AddRef 过的 IStream 仍存活,等 Read 完
    // shell 端 Release 后才 delete(那条链上 session shared_ptr 保活)。
    data_obj->Release();
    drop_src->Release();

    // 兜底:modal 期间若有 widget 重建,EventState 指针即便此前已置 nullptr
    // 也可能在 modal 内被 wndproc 再次写入(同一窗口再收 WM_MOUSEMOVE),所以
    // 退出 modal 再清一次。此时不知道指针是否还有效,safe_to_deref=false 仅
    // nullptr 化,不解引用。
    if (auto* app = jtui::Application::instance()) {
        for (const auto& win : app->windows()) {
            if (win) win->reset_pointer_state(false);
        }
    }

    LOG_INFO(std::string{"drag_out: DoDragDrop hr=0x"}
              + [hr]() {
                  char buf[12];
                  std::snprintf(buf, sizeof(buf), "%08lx",
                                static_cast<unsigned long>(hr));
                  return std::string(buf);
              }()
              + " effect=" + std::to_string(effect));

    return (hr == DRAGDROP_S_DROP) && (effect != DROPEFFECT_NONE);
}

}  // namespace jtcli

#endif  // _WIN32
