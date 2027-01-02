#include "ClipboardAndFileSync.h"

#ifdef _WIN32

#include <windows.h>
#include <objbase.h>
#include <ole2.h>
#include <oleauto.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <shlguid.h>
#include <knownfolders.h>
#include <exdisp.h>
#include <servprov.h>
#include <gdiplus.h>
#include <wincrypt.h>
#include <wrl/client.h>

#include "AppLogger.h"
#include "Util.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <cwchar>
#include <deque>
#include <filesystem>
#include <mutex>
#include <thread>
#include <type_traits>
#include <unordered_map>

#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "oleaut32.lib")
#pragma comment(lib, "uuid.lib")
#pragma comment(lib, "gdiplus.lib")
#pragma comment(lib, "crypt32.lib")
#pragma comment(lib, "shell32.lib")

using Microsoft::WRL::ComPtr;

namespace ClipboardAndFileSync
{
    namespace
    {
        uint64_t NowSteadyMs() noexcept
        {
            return static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now().time_since_epoch()).count());
        }

        uint64_t NowEpochSec() noexcept
        {
            auto const now = std::chrono::system_clock::now().time_since_epoch();
            if (now.count() <= 0) return 0u;
            return static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::seconds>(now).count());
        }

        struct ScopedComApt
        {
            bool initialized{ false };
            ScopedComApt() noexcept
            {
                HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
                initialized = SUCCEEDED(hr);
            }
            ~ScopedComApt()
            {
                if (initialized)
                {
                    CoUninitialize();
                }
            }
        };

        std::mutex g_gdiplusMutex;
        ULONG_PTR g_gdiplusToken = 0;

        bool EnsureGdiplusStarted()
        {
            std::lock_guard<std::mutex> lock(g_gdiplusMutex);
            if (g_gdiplusToken != 0) return true;
            Gdiplus::GdiplusStartupInput input{};
            return Gdiplus::GdiplusStartup(&g_gdiplusToken, &input, nullptr) == Gdiplus::Ok;
        }

        bool FindEncoderClsid(CLSID& outClsid, wchar_t const* mime)
        {
            UINT num = 0;
            UINT size = 0;
            if (Gdiplus::GetImageEncodersSize(&num, &size) != Gdiplus::Ok || size == 0)
            {
                return false;
            }
            std::vector<uint8_t> buf(size);
            auto* codecs = reinterpret_cast<Gdiplus::ImageCodecInfo*>(buf.data());
            if (Gdiplus::GetImageEncoders(num, size, codecs) != Gdiplus::Ok)
            {
                return false;
            }
            for (UINT i = 0; i < num; ++i)
            {
                if (codecs[i].MimeType && std::wcscmp(codecs[i].MimeType, mime) == 0)
                {
                    outClsid = codecs[i].Clsid;
                    return true;
                }
            }
            return false;
        }

        // Keep decoding and Shell thumbnail providers off both the tray and
        // transfer threads. Pending work is bounded and contains no file tokens.
        class ThumbnailWorker
        {
        public:
            template<typename Work>
            static void Submit(Work work, bool onlyIfIdle = false) noexcept try
            {
                auto& worker = Shared();
                {
                    std::lock_guard lock(worker.mutex);
                    // Never build a backlog of large screenshots. If the worker
                    // is occupied, retain the type icon without keeping bytes.
                    if (onlyIfIdle && (worker.busy || !worker.pending.empty())) return;
                    if (worker.pending.size() >= 32) worker.pending.pop_front();
                    worker.pending.emplace_back(std::move(work));
                }
                worker.ready.notify_one();
            }
            catch (...) { /* A preview must not interrupt clipboard sync. */ }

            ~ThumbnailWorker()
            {
                {
                    std::lock_guard lock(mutex);
                    stopping = true;
                    pending.clear();
                }
                ready.notify_one();
                thread.join();
            }

        private:
            static ThumbnailWorker& Shared()
            {
                static ThumbnailWorker worker;
                return worker;
            }

            ThumbnailWorker() : thread([this] {
                ScopedComApt com;
                for (;;)
                {
                    std::function<void()> next;
                    {
                        std::unique_lock lock(mutex);
                        ready.wait(lock, [&] { return stopping || !pending.empty(); });
                        if (stopping) return;
                        next = std::move(pending.front());
                        pending.pop_front();
                        busy = true;
                    }
                    try { next(); } catch (...) { /* Keep the type icon. */ }
                    std::lock_guard lock(mutex);
                    busy = false;
                }
            }) {}

            std::mutex mutex;
            std::condition_variable ready;
            std::deque<std::function<void()>> pending;
            bool stopping{ false };
            bool busy{ false };
            std::thread thread;
        };

        std::string ThumbnailJpeg(Gdiplus::Bitmap& source)
        {
            if (source.GetLastStatus() != Gdiplus::Ok) return {};
            auto w = source.GetWidth(), h = source.GetHeight();
            if (!w || !h || w > 32768 || h > 32768 || uint64_t(w) * h > 32ull * 1024 * 1024) return {};
            auto const edge = (std::max)({ 48u, w, h });
            INT const width = static_cast<INT>((std::max)(1u, 48u * w / edge));
            INT const height = static_cast<INT>((std::max)(1u, 48u * h / edge));
            Gdiplus::Bitmap preview(width, height, PixelFormat24bppRGB);
            {
                Gdiplus::Graphics graphics(&preview);
                graphics.Clear(Gdiplus::Color(255, 236, 240, 240));
                graphics.SetInterpolationMode(Gdiplus::InterpolationModeHighQualityBilinear);
                if (graphics.DrawImage(&source, 0, 0, width, height) != Gdiplus::Ok) return {};
            }
            CLSID jpeg{};
            ComPtr<IStream> stream;
            if (!FindEncoderClsid(jpeg, L"image/jpeg")
                || FAILED(CreateStreamOnHGlobal(nullptr, TRUE, &stream))
                || preview.Save(stream.Get(), &jpeg, nullptr) != Gdiplus::Ok) return {};
            STATSTG stat{};
            if (FAILED(stream->Stat(&stat, STATFLAG_NONAME))
                || !stat.cbSize.QuadPart || stat.cbSize.QuadPart > 3072
                || FAILED(stream->Seek(LARGE_INTEGER{}, STREAM_SEEK_SET, nullptr))) return {};
            BYTE data[3072];
            ULONG count = 0;
            if (FAILED(stream->Read(data, stat.cbSize.LowPart, &count)) || count != stat.cbSize.LowPart) return {};
            char encoded[4097];
            DWORD size = sizeof(encoded);
            if (!CryptBinaryToStringA(data, count, CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF, encoded, &size)) return {};
            return std::string(encoded);
        }

        constexpr size_t kMaxPngPreviewBytes = 16u * 1024u * 1024u;

        std::string ThumbnailFromPng(std::vector<uint8_t> const& bytes)
        {
            if (bytes.size() < 24 || bytes.size() > kMaxPngPreviewBytes
                || std::memcmp(bytes.data(), "\x89PNG\r\n\x1a\n\x00\x00\x00\x0dIHDR", 16) != 0) return {};
            auto read32 = [&](size_t i) {
                return (uint32_t(bytes[i]) << 24) | (uint32_t(bytes[i+1]) << 16)
                    | (uint32_t(bytes[i+2]) << 8) | bytes[i+3];
            };
            auto const w = read32(16), h = read32(20);
            if (!w || !h || w > 32768 || h > 32768 || uint64_t(w) * h > 32ull * 1024 * 1024
                || !EnsureGdiplusStarted()) return {};
            ComPtr<IStream> stream;
            ULONG count = 0;
            if (FAILED(CreateStreamOnHGlobal(nullptr, TRUE, &stream))
                || FAILED(stream->Write(bytes.data(), static_cast<ULONG>(bytes.size()), &count))
                || count != bytes.size()
                || FAILED(stream->Seek(LARGE_INTEGER{}, STREAM_SEEK_SET, nullptr))) return {};
            Gdiplus::Bitmap bitmap(stream.Get());
            return ThumbnailJpeg(bitmap);
        }

        std::string ThumbnailFromFile(std::wstring const& path)
        {
            // Do not ask Shell to fetch network shares, shortcuts or cloud placeholders.
            if (path.size() < 4 || path[1] != L':' || path[2] != L'\\'
                || path.find(L':', 2) != std::wstring::npos
                || GetDriveTypeW(path.substr(0, 3).c_str()) != DRIVE_FIXED) return {};
            auto const kind = HistoryFileKind({ { Util::WideToUtf8(path), false, 0 } }, 1);
            if (kind != "image" && kind != "video") return {};
            DWORD const attrs = GetFileAttributesW(path.c_str());
            if (attrs == INVALID_FILE_ATTRIBUTES
                || (attrs & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_OFFLINE))
                || !EnsureGdiplusStarted()) return {};
            ComPtr<IShellItemImageFactory> item;
            if (FAILED(SHCreateItemFromParsingName(path.c_str(), nullptr, IID_PPV_ARGS(&item)))) return {};
            HBITMAP bitmap = nullptr;
            if (FAILED(item->GetImage(SIZE{ 64, 64 }, SIIGBF_THUMBNAILONLY, &bitmap)) || !bitmap) return {};
            std::unique_ptr<std::remove_pointer_t<HBITMAP>, decltype(&DeleteObject)> cleanup(bitmap, DeleteObject);
            Gdiplus::Bitmap image(bitmap, nullptr);
            return ThumbnailJpeg(image);
        }

        std::optional<std::vector<uint8_t>> EncodeGdiplusBitmapToPng(Gdiplus::Bitmap* bmp)
        {
            if (!bmp || bmp->GetLastStatus() != Gdiplus::Ok) return std::nullopt;
            CLSID pngClsid{};
            if (!FindEncoderClsid(pngClsid, L"image/png")) return std::nullopt;

            ComPtr<IStream> stream;
            if (FAILED(CreateStreamOnHGlobal(nullptr, TRUE, &stream)) || !stream)
            {
                return std::nullopt;
            }
            if (bmp->Save(stream.Get(), &pngClsid, nullptr) != Gdiplus::Ok)
            {
                return std::nullopt;
            }

            HGLOBAL hMem = nullptr;
            if (FAILED(GetHGlobalFromStream(stream.Get(), &hMem)) || !hMem)
            {
                return std::nullopt;
            }
            SIZE_T sz = GlobalSize(hMem);
            if (sz == 0) return std::nullopt;
            void const* ptr = GlobalLock(hMem);
            if (!ptr) return std::nullopt;

            std::vector<uint8_t> png(sz);
            std::memcpy(png.data(), ptr, sz);
            GlobalUnlock(hMem);
            return png;
        }

        // 将已锁定的 CF_DIB / CF_DIBV5 内存块安全转换为 PNG 字节
        std::optional<std::vector<uint8_t>> EncodeDibMemoryToPng(uint8_t const* raw, size_t totalBytes)
        {
            if (!raw || totalBytes < sizeof(BITMAPINFOHEADER)) return std::nullopt;
            if (!EnsureGdiplusStarted()) return std::nullopt;

            auto const* bih = reinterpret_cast<BITMAPINFOHEADER const*>(raw);
            if (bih->biSize < sizeof(BITMAPINFOHEADER) || bih->biSize > totalBytes) return std::nullopt;

            size_t paletteEntries = 0;
            if (bih->biClrUsed > 0)
            {
                paletteEntries = static_cast<size_t>(bih->biClrUsed);
            }
            else if (bih->biBitCount <= 8)
            {
                paletteEntries = size_t(1) << bih->biBitCount;
            }
            size_t bitfieldBytes = 0;
            if (bih->biCompression == BI_BITFIELDS && bih->biSize == sizeof(BITMAPINFOHEADER))
            {
                bitfieldBytes = 3u * sizeof(DWORD);
            }
            size_t pixelOffset = static_cast<size_t>(bih->biSize) + bitfieldBytes + paletteEntries * sizeof(RGBQUAD);
            if (pixelOffset >= totalBytes) return std::nullopt;

            auto const* bmi = reinterpret_cast<BITMAPINFO const*>(raw);
            void* pixelData = const_cast<uint8_t*>(raw + pixelOffset);
            std::unique_ptr<Gdiplus::Bitmap> bmp(Gdiplus::Bitmap::FromBITMAPINFO(bmi, pixelData));
            return EncodeGdiplusBitmapToPng(bmp.get());
        }

        // 解码 PNG 并生成标准 32bpp Bottom-Up CF_DIB 内存块（兼容微信/画图/Word/浏览器）
        HGLOBAL BuildDibFromPngBytes(std::vector<uint8_t> const& pngBytes)
        {
            if (pngBytes.empty() || !EnsureGdiplusStarted()) return nullptr;

            HGLOBAL hSrc = GlobalAlloc(GMEM_MOVEABLE, pngBytes.size());
            if (!hSrc) return nullptr;
            if (void* dst = GlobalLock(hSrc))
            {
                std::memcpy(dst, pngBytes.data(), pngBytes.size());
                GlobalUnlock(hSrc);
            }
            else
            {
                GlobalFree(hSrc);
                return nullptr;
            }

            ComPtr<IStream> stream;
            if (FAILED(CreateStreamOnHGlobal(hSrc, TRUE, &stream)) || !stream)
            {
                GlobalFree(hSrc);
                return nullptr;
            }

            std::unique_ptr<Gdiplus::Bitmap> bmp(Gdiplus::Bitmap::FromStream(stream.Get()));
            if (!bmp || bmp->GetLastStatus() != Gdiplus::Ok)
            {
                return nullptr;
            }

            UINT w = bmp->GetWidth();
            UINT h = bmp->GetHeight();
            if (w == 0 || h == 0 || w > 32768 || h > 32768) return nullptr;

            Gdiplus::Rect rect(0, 0, static_cast<INT>(w), static_cast<INT>(h));
            Gdiplus::BitmapData locked{};
            if (bmp->LockBits(&rect, Gdiplus::ImageLockModeRead, PixelFormat32bppARGB, &locked) != Gdiplus::Ok)
            {
                return nullptr;
            }

            size_t rowBytes = static_cast<size_t>(w) * 4u;
            size_t imageBytes = rowBytes * static_cast<size_t>(h);
            size_t totalBytes = sizeof(BITMAPINFOHEADER) + imageBytes;

            HGLOBAL hDib = GlobalAlloc(GMEM_MOVEABLE, totalBytes);
            if (!hDib)
            {
                bmp->UnlockBits(&locked);
                return nullptr;
            }

            uint8_t* out = static_cast<uint8_t*>(GlobalLock(hDib));
            if (!out)
            {
                GlobalFree(hDib);
                bmp->UnlockBits(&locked);
                return nullptr;
            }

            auto* hdr = reinterpret_cast<BITMAPINFOHEADER*>(out);
            std::memset(hdr, 0, sizeof(BITMAPINFOHEADER));
            hdr->biSize = sizeof(BITMAPINFOHEADER);
            hdr->biWidth = static_cast<LONG>(w);
            hdr->biHeight = static_cast<LONG>(h); // Bottom-Up 标准 DIB
            hdr->biPlanes = 1;
            hdr->biBitCount = 32;
            hdr->biCompression = BI_RGB;
            hdr->biSizeImage = static_cast<DWORD>(imageBytes);

            uint8_t* dstPixels = out + sizeof(BITMAPINFOHEADER);
            auto const* srcBase = static_cast<uint8_t const*>(locked.Scan0);
            int srcStride = locked.Stride;
            for (UINT y = 0; y < h; ++y)
            {
                uint8_t const* srcRow = srcBase + static_cast<ptrdiff_t>(h - 1 - y) * srcStride;
                uint8_t* dstRow = dstPixels + static_cast<size_t>(y) * rowBytes;
                std::memcpy(dstRow, srcRow, rowBytes);
            }

            GlobalUnlock(hDib);
            bmp->UnlockBits(&locked);
            return hDib;
        }

        bool OpenClipboardWithRetry(HWND owner)
        {
            for (int attempt = 0; attempt < 6; ++attempt)
            {
                if (OpenClipboard(owner) != FALSE) return true;
                Sleep(10);
            }
            return false;
        }

        struct ClipboardFormats
        {
            UINT excludeMonitor{ 0 };
            UINT canIncludeHistory{ 0 };
            UINT png{ 0 };

            static ClipboardFormats const& Get()
            {
                static ClipboardFormats s = [] {
                    ClipboardFormats f{};
                    f.excludeMonitor = RegisterClipboardFormatW(L"ExcludeClipboardContentFromMonitorProcessing");
                    f.canIncludeHistory = RegisterClipboardFormatW(L"CanIncludeInClipboardHistory");
                    f.png = RegisterClipboardFormatW(L"PNG");
                    return f;
                }();
                return s;
            }
        };

        std::wstring QueryKnownFolderPath(REFKNOWNFOLDERID folderId)
        {
            PWSTR raw = nullptr;
            std::wstring out;
            if (SUCCEEDED(SHGetKnownFolderPath(folderId, 0, nullptr, &raw)) && raw)
            {
                out = raw;
                CoTaskMemFree(raw);
            }
            return out;
        }

        bool IsDesktopWindow(HWND fg)
        {
            if (!fg) return false;
            wchar_t cls[64]{};
            if (GetClassNameW(fg, cls, static_cast<int>(std::size(cls))) <= 0) return false;
            if (std::wcscmp(cls, L"Progman") == 0)
            {
                return true;
            }
            if (std::wcscmp(cls, L"WorkerW") == 0)
            {
                return FindWindowExW(fg, nullptr, L"SHELLDLL_DefView", nullptr) != nullptr;
            }
            return false;
        }

        bool IsTaskbarWindow(HWND hwnd)
        {
            if (!hwnd) return false;
            wchar_t cls[64]{};
            if (GetClassNameW(hwnd, cls, static_cast<int>(std::size(cls))) <= 0) return false;
            return std::wcscmp(cls, L"Shell_TrayWnd") == 0
                || std::wcscmp(cls, L"Shell_SecondaryTrayWnd") == 0
                || std::wcscmp(cls, L"NotifyIconOverflowWindow") == 0
                || std::wcscmp(cls, L"TaskListThumbnailWnd") == 0;
        }

        bool IsDesktopOrShellView(HWND hitHwnd, HWND rootHwnd)
        {
            if (IsDesktopWindow(rootHwnd))
            {
                return true;
            }
            HWND cur = hitHwnd;
            for (int depth = 0; cur && depth < 12; ++depth)
            {
                wchar_t cls[64]{};
                if (GetClassNameW(cur, cls, static_cast<int>(std::size(cls))) > 0
                    && std::wcscmp(cls, L"SHELLDLL_DefView") == 0)
                {
                    HWND parent = GetParent(cur);
                    if (parent && IsDesktopWindow(parent))
                    {
                        return true;
                    }
                }
                cur = GetParent(cur);
            }
            return false;
        }

        bool IsExplorerWindow(HWND fg)
        {
            if (!fg) return false;
            wchar_t cls[64]{};
            if (GetClassNameW(fg, cls, static_cast<int>(std::size(cls))) <= 0) return false;
            return std::wcscmp(cls, L"CabinetWClass") == 0 || std::wcscmp(cls, L"ExploreWClass") == 0;
        }

        HWND FindExplorerTabHwnd(HWND targetRoot, std::optional<POINT> hitPt)
        {
            if (!targetRoot) return nullptr;
            if (hitPt.has_value())
            {
                HWND hitHwnd = WindowFromPoint(*hitPt);
                HWND cur = hitHwnd;
                for (int depth = 0; cur && cur != targetRoot && depth < 16; ++depth)
                {
                    wchar_t cls[64]{};
                    if (GetClassNameW(cur, cls, static_cast<int>(std::size(cls))) > 0
                        && std::wcscmp(cls, L"ShellTabWindowClass") == 0)
                    {
                        return cur;
                    }
                    cur = GetParent(cur);
                }
            }
            // Windows 11 多标签页资源管理器：第一个 ShellTabWindowClass 子窗口即该窗口当前激活标签页
            return FindWindowExW(targetRoot, nullptr, L"ShellTabWindowClass", nullptr);
        }

        // 泛化版本：通过 IShellWindows 精准获取任意前台或非焦点后台 File Explorer 窗口（含 Win11 多标签活动标签页）实体路径；
        // 若为“此电脑/主页/图库/网络”等无文件系统虚拟目录则返回 nullopt（由调用方回退至默认目录）
        std::optional<std::wstring> QueryActiveExplorerFolder(HWND targetRoot, std::optional<POINT> hitPt = std::nullopt)
        {
            if (!targetRoot) return std::nullopt;
            ScopedComApt com;
            ComPtr<IShellWindows> shellWindows;
            if (FAILED(CoCreateInstance(CLSID_ShellWindows, nullptr, CLSCTX_ALL, IID_PPV_ARGS(&shellWindows)))
                || !shellWindows)
            {
                return std::nullopt;
            }

            HWND activeTabHwnd = FindExplorerTabHwnd(targetRoot, hitPt);

            long count = 0;
            if (FAILED(shellWindows->get_Count(&count)) || count <= 0)
            {
                return std::nullopt;
            }

            std::optional<std::wstring> fallbackPath;
            for (long i = 0; i < count; ++i)
            {
                VARIANT vIndex{};
                VariantInit(&vIndex);
                vIndex.vt = VT_I4;
                vIndex.lVal = i;

                ComPtr<IDispatch> disp;
                HRESULT hr = shellWindows->Item(vIndex, &disp);
                VariantClear(&vIndex);
                if (FAILED(hr) || !disp) continue;

                ComPtr<IWebBrowserApp> webApp;
                if (FAILED(disp.As(&webApp)) || !webApp) continue;

                SHANDLE_PTR rawHwnd = 0;
                if (FAILED(webApp->get_HWND(&rawHwnd))) continue;
                if (reinterpret_cast<HWND>(rawHwnd) != targetRoot) continue;

                ComPtr<IServiceProvider> sp;
                if (FAILED(webApp.As(&sp)) || !sp) continue;

                ComPtr<IShellBrowser> browser;
                if (FAILED(sp->QueryService(SID_STopLevelBrowser, IID_PPV_ARGS(&browser))) || !browser) continue;

                HWND browserHwnd = nullptr;
                browser->GetWindow(&browserHwnd);
                bool matchesActiveTab = (activeTabHwnd != nullptr && browserHwnd == activeTabHwnd);

                ComPtr<IShellView> shellView;
                if (FAILED(browser->QueryActiveShellView(&shellView)) || !shellView) continue;

                ComPtr<IFolderView> folderView;
                if (FAILED(shellView.As(&folderView)) || !folderView) continue;

                ComPtr<IPersistFolder2> persistFolder;
                if (FAILED(folderView->GetFolder(IID_PPV_ARGS(&persistFolder))) || !persistFolder) continue;

                PIDLIST_ABSOLUTE pidl = nullptr;
                if (FAILED(persistFolder->GetCurFolder(&pidl)) || !pidl) continue;

                wchar_t pathBuf[MAX_PATH * 4]{};
                bool ok = SHGetPathFromIDListW(pidl, pathBuf) != FALSE && pathBuf[0] != L'\0';
                CoTaskMemFree(pidl);

                if (ok)
                {
                    if (matchesActiveTab || activeTabHwnd == nullptr)
                    {
                        return std::wstring(pathBuf);
                    }
                    if (!fallbackPath.has_value())
                    {
                        fallbackPath = std::wstring(pathBuf);
                    }
                }
                else if (matchesActiveTab)
                {
                    // 精确命中当前活动标签页且为虚拟目录（此电脑/主页/图库等）：直接返回 nullopt 触发默认目录回退
                    return std::nullopt;
                }
            }
            return fallbackPath;
        }

        std::optional<uint64_t> QueryWin32FreeDiskSpace(std::filesystem::path const& dir)
        {
            ULARGE_INTEGER freeBytesAvailable{};
            std::wstring wideDir = dir.wstring();
            if (GetDiskFreeSpaceExW(wideDir.c_str(), &freeBytesAvailable, nullptr, nullptr) != FALSE)
            {
                return static_cast<uint64_t>(freeBytesAvailable.QuadPart);
            }
            return std::nullopt;
        }

        void InjectSyntheticCtrlV()
        {
            INPUT inputs[4]{};
            bool ctrlDown = (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0;
            int idx = 0;

            if (!ctrlDown)
            {
                inputs[idx].type = INPUT_KEYBOARD;
                inputs[idx].ki.wVk = VK_CONTROL;
                ++idx;
            }
            inputs[idx].type = INPUT_KEYBOARD;
            inputs[idx].ki.wVk = 'V';
            ++idx;

            inputs[idx].type = INPUT_KEYBOARD;
            inputs[idx].ki.wVk = 'V';
            inputs[idx].ki.dwFlags = KEYEVENTF_KEYUP;
            ++idx;

            if (!ctrlDown)
            {
                inputs[idx].type = INPUT_KEYBOARD;
                inputs[idx].ki.wVk = VK_CONTROL;
                inputs[idx].ki.dwFlags = KEYEVENTF_KEYUP;
                ++idx;
            }
            SendInput(static_cast<UINT>(idx), inputs, sizeof(INPUT));
        }

        std::wstring FormatIndexHeadline(ClipboardSync::RemoteFileIndexPayload const& idx)
        {
            if (idx.items.empty())
            {
                return std::to_wstring(idx.itemCount) + L" 项文件";
            }
            std::wstring first = Util::Utf8ToWide(idx.items.front().name);
            if (idx.itemCount <= 1) return first;
            return first + L" 等 " + std::to_wstring(idx.itemCount) + L" 项";
        }

        std::wstring FormatDragHeadline(ClipboardSync::DragSessionSyncPayload const& drag)
        {
            if (drag.items.empty())
            {
                int count = (std::max)(1, drag.itemCount);
                return std::to_wstring(count) + L" 项拖拽文件";
            }
            std::wstring first = Util::Utf8ToWide(drag.items.front().name);
            if (drag.itemCount <= 1) return first;
            return first + L" 等 " + std::to_wstring(drag.itemCount) + L" 项";
        }
    } // namespace

    void RequestFileThumbnail(std::wstring path, std::function<void(std::string)> completion)
    {
        ThumbnailWorker::Submit([path = std::move(path), completion = std::move(completion)] {
            auto preview = ThumbnailFromFile(path);
            if (!preview.empty()) completion(std::move(preview));
        });
    }

    std::wstring DefaultPasteDirectoryPath()
    {
        std::wstring downloads = QueryKnownFolderPath(FOLDERID_Downloads);
        if (downloads.empty())
        {
            std::wstring profile = Util::EnvironmentPath(L"USERPROFILE");
            if (!profile.empty())
            {
                downloads = Util::JoinPath(profile, L"Downloads");
            }
        }
        if (downloads.empty())
        {
            downloads = L".";
        }
        return Util::JoinPath(downloads, L"MiDisplay");
    }

    void OpenFolderAndSelectPath(std::wstring const& targetPath, std::wstring const& fallbackDir)
    {
        if (!targetPath.empty())
        {
            std::error_code ec;
            if (std::filesystem::exists(std::filesystem::path(targetPath), ec))
            {
                ScopedComApt com;
                PIDLIST_ABSOLUTE pidl = nullptr;
                if (SUCCEEDED(SHParseDisplayName(targetPath.c_str(), nullptr, &pidl, 0, nullptr)) && pidl)
                {
                    HRESULT hr = SHOpenFolderAndSelectItems(pidl, 0, nullptr, 0);
                    CoTaskMemFree(pidl);
                    if (SUCCEEDED(hr)) return;
                }
                std::wstring args = L"/select,\"" + targetPath + L"\"";
                ShellExecuteW(nullptr, L"open", L"explorer.exe", args.c_str(), nullptr, SW_SHOWNORMAL);
                return;
            }
        }
        std::wstring dir = fallbackDir.empty() ? DefaultPasteDirectoryPath() : fallbackDir;
        std::error_code ec;
        std::filesystem::create_directories(std::filesystem::path(dir), ec);
        ShellExecuteW(nullptr, L"open", dir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    }

    std::optional<std::wstring> PickFolderDialog(void* ownerHwnd, std::wstring const& initialDir)
    {
        ScopedComApt com;
        ComPtr<IFileOpenDialog> dlg;
        if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dlg)))
            || !dlg)
        {
            return std::nullopt;
        }

        DWORD opts = 0;
        if (SUCCEEDED(dlg->GetOptions(&opts)))
        {
            dlg->SetOptions(opts | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST);
        }
        dlg->SetTitle(L"选择跨机粘贴默认接收目录");

        if (!initialDir.empty())
        {
            ComPtr<IShellItem> startItem;
            if (SUCCEEDED(SHCreateItemFromParsingName(initialDir.c_str(), nullptr, IID_PPV_ARGS(&startItem))) && startItem)
            {
                dlg->SetFolder(startItem.Get());
            }
        }

        if (FAILED(dlg->Show(reinterpret_cast<HWND>(ownerHwnd))))
        {
            return std::nullopt;
        }

        ComPtr<IShellItem> result;
        if (FAILED(dlg->GetResult(&result)) || !result)
        {
            return std::nullopt;
        }

        PWSTR raw = nullptr;
        if (FAILED(result->GetDisplayName(SIGDN_FILESYSPATH, &raw)) || !raw)
        {
            return std::nullopt;
        }
        std::wstring chosen(raw);
        CoTaskMemFree(raw);
        return chosen;
    }

    struct Manager::Impl
    {
        struct SendSession
        {
            bool rustChunks{ false };
            std::string transferId;
            uint16_t streamId{ 0 };
            uint32_t slotId{ 0 };
            std::vector<std::filesystem::path> sourcePaths;
            std::string targetOs;
            uint64_t startedAtTick{ 0 };
            int dirsSent{ 0 };
            std::string topExts{ "none" };

            std::atomic<bool> cancelled{ false };
            std::atomic<bool> paused{ false };
            std::atomic<bool> finished{ false };

            std::mutex ctrlMutex;
            std::condition_variable ctrlCv;
            std::deque<ClipboardSync::BulkFrame> pendingOnResume;

            std::thread worker;
        };

        struct ReceiveQueuedFrame
        {
            PeerProtocol::PeerMessageType msgType{ PeerProtocol::PeerMessageType::FileChunkData };
            std::vector<uint8_t> payload;
        };

        struct ReceiveSession
        {
            bool offeredRustChunks{ false };
            std::optional<bool> rustChunks;
            std::string transferId;
            uint16_t streamId{ 0 };
            uint32_t slotId{ 0 };
            ClipboardSync::PasteTargetKind targetKind{ ClipboardSync::PasteTargetKind::OtherApp };
            bool isDragDrop{ false };
            bool isDropFallbackToDefault{ false };
            ClipboardHistoryStore::FilePreview preview;
            std::wstring destDir;
            uint64_t startedAtTick{ 0 };

            std::atomic<bool> paused{ false };
            std::atomic<bool> aborted{ false };
            std::atomic<bool> finished{ false };

            std::mutex queueMutex;
            std::condition_variable queueNotEmptyCv;
            std::condition_variable queueNotFullCv;
            std::deque<ReceiveQueuedFrame> queue;
            bool closed{ false };
            std::string abortReason;

            std::unique_ptr<ClipboardSync::FileTransferReceiver> receiver;
            uint64_t lastProgressFeedbackMs{ 0 };
            uint64_t lastThroughputLogMs{ 0 };
            std::thread writerThread;
        };

        HWND listenerHwnd{ nullptr };
        bool listenerRegistered{ false };
        bool pasteHotkeyRegistered{ false };
        uint64_t hotkeySuspendUntilMs{ 0 };

        bool enabled{ true };
        bool controlConnected{ false };
        bool bulkConnected{ false };
        std::string peerOs{ "macos" };
        std::wstring defaultPasteDir;
        Callbacks callbacks;

        ClipboardSync::ClipboardStateMachine stateMachine;
        ClipboardSync::ClipboardClockHandshake clockHandshake;
        uint64_t clockDeadlineMs{ 0 };
        uint64_t controlSession{ 0 };
        uint64_t bulkSession{ 0 };
        uint64_t nextEnabledEpoch{ 0 };
        std::atomic<uint64_t> enabledEpoch{ 0 };
        DWORD clipboardSequence{ 0 };
        bool notifiedWhileWaiting{ false };
        DWORD waitingBulkSequence{ 0 };
        uint64_t retryClipboardAtMs{ 0 };

        // Phase 2 core-rs M6 薄壳桥接（严格叶子锁 rustBridgeMutex，绝不在其内部获取其他锁）
        mutable std::mutex rustBridgeMutex;
        TransferEngineBackend transferEngineBackend{ ResolveTransferEngineBackendFromEnv() };
        std::atomic<bool> rustEnabledState{ true };
        std::string localHostIdUtf8;
        RustClipboardFileBridge rustBridge;

        // 多槽传输状态与终态墓碑表（叶子锁 trackerMutex，确保 UI 快照读取 100% 线程安全）
        mutable std::mutex trackerMutex;
        MultiTransferTracker multiTracker;

        // 16 槽多 Token TTL 表（10 分钟）+ 兼容拖拽槽（叶子锁 tokenMutex）
        mutable std::mutex tokenMutex;
        FileTokenTable fileTokenTable;
        DragFileTokenSlot dragFileToken;

        // 并发接收落盘同名冲突串行化互斥锁（叶子锁）
        std::mutex destRenameMutex;

        // 目标端活跃远端拖拽会话（仅在托盘线程访问）
        std::optional<ClipboardSync::DragSessionSyncPayload> activeRemoteDrag;

        // 并发多路发送会话表（最多 4 路活跃，W6 永不在 UI 线程同步 join）
        mutable std::mutex sendMutex;
        std::unordered_map<std::string, std::shared_ptr<SendSession>> sendSessions;
        std::vector<std::shared_ptr<SendSession>> retiringSendSessions;

        // 并发多路接收会话表（每路独立有界 16 帧串行写盘队列，绝不阻塞 Bulk 读循环）
        mutable std::mutex recvMutex;
        std::unordered_map<uint16_t, std::shared_ptr<ReceiveSession>> receiveSessionsByStream;
        std::unordered_map<std::string, std::shared_ptr<ReceiveSession>> receiveSessionsByTransfer;
        std::vector<std::shared_ptr<ReceiveSession>> retiringReceiveSessions;

        // Preview work only retains a weak reference. The owner and entry ID
        // are revalidated before publishing, even after a clear or disconnect.
        std::shared_ptr<ClipboardHistoryStore> historyStore = std::make_shared<ClipboardHistoryStore>();

        // 剪贴板二进制 Blob 接收（叶子锁 blobMutex，独立于文件接收会话）
        std::mutex blobMutex;
        ClipboardSync::ClipboardBlobReceiver blobReceiver;
        uint64_t blobControlSession{ 0 }; // 仅在 blobMutex 内访问
        uint64_t blobBulkSession{ 0 };
        std::atomic<uint64_t> blobGeneration{ 0 };

        // 剪贴板 Blob 异步发送线程
        std::mutex blobSendMutex;
        std::thread blobSendThread;
        std::atomic<bool> stopping{ true };
        std::atomic<uint16_t> queuedBlobStream{ 0 };
        std::atomic<uint16_t> nextStreamId{ 100 };
        std::atomic<uint16_t> nextBlobStreamId{ 1 };

        bool IsCurrentSession(uint64_t session, uint64_t bulk = 0) const
        {
            return session && !stopping.load(std::memory_order_acquire)
                && (!callbacks.isCurrentSession || (callbacks.isCurrentSession(false, session)
                    && (!bulk || callbacks.isCurrentSession(true, bulk))));
        }

        uint64_t PublishClipboardPreference(bool value)
        {
            enabled = value;
            if (value)
                nextEnabledEpoch = nextEnabledEpoch >= PeerProtocol::kMaxClipboardClockId ? 1 : nextEnabledEpoch + 1;
            uint64_t const epoch = value ? nextEnabledEpoch : 0;
            enabledEpoch.store(epoch, std::memory_order_release);
            return epoch;
        }

        void ResetClipboardGate(uint64_t requestId = 0)
        {
            clockHandshake.Reset();
            clockDeadlineMs = 0;
            retryClipboardAtMs = 0;
            waitingBulkSequence = 0;
            notifiedWhileWaiting = false;
            stateMachine.RecordSelfWrite(0);
            // 只记录序号，握手完成时重新检查最新内容及隐私标志，绝不重播开启前的剪贴板。
            clipboardSequence = GetClipboardSequenceNumber();
            if (enabled && controlConnected)
            {
                clockHandshake.Begin(requestId);
                clockDeadlineMs = NowSteadyMs() + 1500;
            }
        }

        bool IsNewClipboardSequence(DWORD seq) const
        {
            return seq && (seq != clipboardSequence || seq == waitingBulkSequence) && !stateMachine.IsSelfWrite(seq);
        }

        bool CanApplyRemoteClipboard() const
        {
            if (!enabled || !controlConnected || !IsCurrentSession(controlSession)) return false;
            bool const waiting = !clockHandshake.Ready() || waitingBulkSequence || retryClipboardAtMs;
            return !waiting || !IsNewClipboardSequence(GetClipboardSequenceNumber());
        }

        void WaitForClipboardBulk(DWORD seq)
        {
            // Control 可能先于 Bulk 就绪。短暂保留序号，不保留待分享的数据，也不让旧索引继续拦截 Ctrl+V。
            waitingBulkSequence = seq;
            retryClipboardAtMs = NowSteadyMs() + 1500;
            if (stateMachine.IsRemoteFileIndexArmed())
            {
                stateMachine.OnLocalNonSyncCopy();
                SyncRustClearRemoteFileIndex();
                SyncPasteHotkey();
                NotifyUi();
            }
            else UpdateTimerNeed();
        }

        void CancelBlobSend()
        {
            // 调度器可能仍有待发帧。清除并唤醒阻塞入队者，流号重用时再解锁。
            uint16_t const id = queuedBlobStream.exchange(0, std::memory_order_acq_rel);
            if (!id) return;
            historyStore->CancelPendingSend();
            if (callbacks.purgeBulkStream) callbacks.purgeBulkStream(id, true);
        }

        void ResetClipboardBlobs(bool bulkOnly = false)
        {
            {
                std::lock_guard<std::mutex> lock(blobMutex);
                // 新 Bulk 首包可能抢在托盘线程处理新连接通知前到达。仅清理旧通道。
                if (!bulkOnly || blobBulkSession != bulkSession)
                {
                    if (!bulkOnly) blobGeneration.fetch_add(1, std::memory_order_acq_rel);
                    blobControlSession = controlSession;
                    blobBulkSession = 0;
                    blobReceiver.Reset();
                }
            }
            CancelBlobSend();
        }

        // 文件传输流专用号段：100..65535 循环分配，绝不与剪贴板 Blob 号段 1..99 冲突
        uint16_t AllocateStreamId() noexcept
        {
            uint16_t cur = nextStreamId.load(std::memory_order_relaxed);
            for (;;)
            {
                uint16_t id = (cur < 100u) ? static_cast<uint16_t>(100u) : cur;
                uint16_t next = (id == 65535u) ? static_cast<uint16_t>(100u) : static_cast<uint16_t>(id + 1u);
                if (nextStreamId.compare_exchange_weak(cur, next, std::memory_order_relaxed))
                {
                    return id;
                }
            }
        }

        // 剪贴板 Blob 专用循环号段：1..99，彻底避免与对端文件传输 100..65535 在同一调度器内撞号
        uint16_t AllocateBlobStreamId() noexcept
        {
            uint16_t cur = nextBlobStreamId.load(std::memory_order_relaxed);
            for (;;)
            {
                uint16_t id = (cur < 1u || cur > 99u) ? static_cast<uint16_t>(1u) : cur;
                uint16_t next = (id >= 99u) ? static_cast<uint16_t>(1u) : static_cast<uint16_t>(id + 1u);
                if (nextBlobStreamId.compare_exchange_weak(cur, next, std::memory_order_relaxed))
                {
                    return id;
                }
            }
        }

        void PostToTray(std::function<void()> fn)
        {
            if (callbacks.dispatchToTray && !stopping.load(std::memory_order_acquire))
            {
                callbacks.dispatchToTray(std::move(fn));
            }
        }

        static uint64_t TransferIdToNumeric(std::string_view transferId) noexcept
        {
            uint64_t hash = 14695981039346656037ull;
            for (unsigned char ch : transferId)
            {
                hash ^= static_cast<uint64_t>(ch);
                hash *= 1099511628211ull;
            }
            return (hash == 0ull) ? 1ull : hash;
        }

        void EnsureRustBridgeInitializedLocked() noexcept
        {
            if (transferEngineBackend != TransferEngineBackend::RustCoreV3 || rustBridge.IsInitialized())
            {
                return;
            }
            try
            {
                std::string const hostId = localHostIdUtf8.empty() ? std::string("windows-local") : localHostIdUtf8;
                if (rustBridge.Initialize(hostId, "MiDisplay-Windows", "windows", true))
                {
                    (void)rustBridge.SetClipboardSyncEnabled(rustEnabledState.load(std::memory_order_acquire));
                }
            }
            catch (...)
            {
            }
        }

        void ShutdownRustBridge() noexcept
        {
            try
            {
                std::lock_guard<std::mutex> lock(rustBridgeMutex);
                rustBridge.Shutdown();
            }
            catch (...)
            {
            }
        }

        void SyncRustClipboardEnabled(bool isEnabled) noexcept
        {
            rustEnabledState.store(isEnabled, std::memory_order_release);
            try
            {
                std::lock_guard<std::mutex> lock(rustBridgeMutex);
                if (transferEngineBackend != TransferEngineBackend::RustCoreV3) return;
                EnsureRustBridgeInitializedLocked();
                if (rustBridge.IsInitialized())
                {
                    (void)rustBridge.SetClipboardSyncEnabled(isEnabled);
                }
            }
            catch (...)
            {
            }
        }

        void SyncRustClearRemoteFileIndex() noexcept
        {
            try
            {
                std::lock_guard<std::mutex> lock(rustBridgeMutex);
                if (transferEngineBackend != TransferEngineBackend::RustCoreV3 || !rustBridge.IsInitialized())
                {
                    return;
                }
                (void)rustBridge.ClearRemoteFileIndex();
            }
            catch (...)
            {
            }
        }

        void SyncRustArmRemoteFileIndex(ClipboardSync::RemoteFileIndexPayload const& pkt) noexcept
        {
            try
            {
                std::lock_guard<std::mutex> lock(rustBridgeMutex);
                if (transferEngineBackend != TransferEngineBackend::RustCoreV3) return;
                EnsureRustBridgeInitializedLocked();
                if (!rustBridge.IsInitialized()) return;

                int64_t const nowUs = RustClipboardFileBridge::CurrentMonotonicUs();
                int64_t const expiresUs = nowUs + 600000000LL;
                uint32_t const itemCount = pkt.itemCount > 0 ? static_cast<uint32_t>(pkt.itemCount) : 0u;

                std::string json;
                json.reserve(256u + pkt.token.size() + pkt.originHostId.size());
                json.append("{\"kind\":\"file_index\",\"origin_host_id\":\"");
                json.append(RustClipboardFileBridge::EscapeJsonString(pkt.originHostId));
                json.append("\",\"logical_clock\":");
                json.append(std::to_string(pkt.clock));
                json.append(",\"token_hex\":\"");
                json.append(RustClipboardFileBridge::EscapeJsonString(pkt.token));
                json.append("\",\"item_count\":");
                json.append(std::to_string(itemCount));
                json.append(",\"total_known_bytes\":");
                json.append(std::to_string(pkt.knownBytes));
                json.append(",\"items\":[");
                for (size_t i = 0; i < pkt.items.size(); ++i)
                {
                    auto const& item = pkt.items[i];
                    if (i > 0u) json.push_back(',');
                    json.append("{\"name\":\"");
                    json.append(RustClipboardFileBridge::EscapeJsonString(item.name));
                    json.append("\",\"size_bytes\":");
                    json.append(item.isDir ? "null" : std::to_string(item.sizeBytes));
                    json.append(",\"is_dir\":");
                    json.append(item.isDir ? "true" : "false");
                    json.push_back('}');
                }
                json.append("],\"issued_mono_us\":");
                json.append(std::to_string(nowUs));
                json.append(",\"expires_mono_us\":");
                json.append(std::to_string(expiresUs));
                json.push_back('}');

                (void)rustBridge.IngestRemoteClipboardJson(json, nowUs);
            }
            catch (...)
            {
            }
        }

        void SyncRustUpsertTransfer(
            std::string_view transferId,
            uint32_t itemCount,
            uint64_t bytesDone,
            uint64_t totalBytes) noexcept
        {
            if (transferId.empty()) return;
            try
            {
                std::lock_guard<std::mutex> lock(rustBridgeMutex);
                if (transferEngineBackend != TransferEngineBackend::RustCoreV3) return;
                EnsureRustBridgeInitializedLocked();
                if (!rustBridge.IsInitialized()) return;
                (void)rustBridge.UpsertTransferSummary(
                    TransferIdToNumeric(transferId),
                    itemCount,
                    bytesDone,
                    totalBytes);
            }
            catch (...)
            {
            }
        }

        void SyncRustRemoveTransfer(std::string_view transferId) noexcept
        {
            if (transferId.empty()) return;
            try
            {
                std::lock_guard<std::mutex> lock(rustBridgeMutex);
                if (transferEngineBackend != TransferEngineBackend::RustCoreV3 || !rustBridge.IsInitialized())
                {
                    return;
                }
                (void)rustBridge.RemoveTransferSummary(TransferIdToNumeric(transferId));
            }
            catch (...)
            {
            }
        }

        void SyncRustCancelTransfer(std::string_view transferId) noexcept
        {
            if (transferId.empty()) return;
            try
            {
                std::lock_guard<std::mutex> lock(rustBridgeMutex);
                if (transferEngineBackend != TransferEngineBackend::RustCoreV3 || !rustBridge.IsInitialized())
                {
                    return;
                }
                (void)rustBridge.CancelTransfer(TransferIdToNumeric(transferId));
            }
            catch (...)
            {
            }
        }

        void NotifyUi()
        {
            if (callbacks.onStateChanged)
            {
                callbacks.onStateChanged();
            }
            UpdateTimerNeed();
        }

        void PreviewHistory(uint32_t id, std::wstring path = {}, std::vector<uint8_t> largePng = {})
        {
            std::weak_ptr<ClipboardHistoryStore> weak = historyStore;
            auto finish = [weak, id, dispatch = callbacks.dispatchToTray,
                           changed = callbacks.onHistoryChanged](std::string preview) {
                if (auto store = weak.lock(); store && store->SetThumbnail(id, std::move(preview))
                    && dispatch && changed) dispatch(changed);
            };
            if (!largePng.empty())
            {
                if (largePng.capacity() > kMaxPngPreviewBytes) return;
                ThumbnailWorker::Submit([weak, finish = std::move(finish), bytes = std::move(largePng)] {
                    if (!weak.expired()) finish(ThumbnailFromPng(bytes));
                }, /*onlyIfIdle=*/true);
                return;
            }
            if (!path.empty())
            {
                RequestFileThumbnail(std::move(path), std::move(finish));
                return;
            }
            ThumbnailWorker::Submit([weak, id, finish = std::move(finish)] {
                auto store = weak.lock();
                if (!store) return;
                if (auto data = store->FindPayload(id); data && data->isImage)
                    finish(ThumbnailFromPng(data->pngBytes));
            });
        }

        bool RecordSharedBlob(std::string_view mime, std::vector<uint8_t>& bytes,
                              std::string const& peerHostId, uint64_t stamp,
                              bool local = false, std::optional<uint64_t> generation = {})
        {
            if (bytes.empty()) return false;
            bool const png = mime == "image/png";
            bool const large = bytes.size() > kMaxClipboardHistoryPayloadBytes;
            uint32_t id = 0;
            if (large)
            {
                std::string_view data(reinterpret_cast<char const*>(bytes.data()), bytes.size());
                id = historyStore->RecordLargePreview(mime, data, peerHostId, stamp, local, generation);
            }
            else if (png)
                id = historyStore->RecordImagePng(std::move(bytes), peerHostId, {}, stamp, local, generation);
            else if (mime == "text/plain")
                id = historyStore->RecordText(std::string(bytes.begin(), bytes.end()), peerHostId, {}, stamp, local, generation);
            if (id && png)
            {
                if (large) PreviewHistory(id, {}, std::move(bytes));
                else PreviewHistory(id);
            }
            return id != 0;
        }

        void RecordFiles(ClipboardSync::RemoteFileIndexPayload const& index,
                         std::vector<std::filesystem::path> const* paths = nullptr)
        {
            auto const id = historyStore->RecordFiles(index, paths != nullptr, NowEpochSec());
            if (!id) return;
            if (paths && paths->size() == 1)
            {
                auto const kind = HistoryFileKind(index.items, index.itemCount);
                if (kind == "image" || kind == "video") PreviewHistory(id, paths->front().wstring());
            }
            NotifyHistoryChanged();
        }

        void NotifyHistoryChanged()
        {
            if (callbacks.onHistoryChanged)
            {
                callbacks.onHistoryChanged();
            }
        }

        void UpdateTimerNeed()
        {
            if (!callbacks.onTransferTimerNeeded) return;
            bool hasTrackerItems = false;
            {
                std::lock_guard<std::mutex> lock(trackerMutex);
                hasTrackerItems = multiTracker.HasVisibleOrOngoing();
            }
            bool hasRetiring = false;
            {
                std::lock_guard<std::mutex> lock(sendMutex);
                hasRetiring = !retiringSendSessions.empty();
            }
            if (!hasRetiring)
            {
                std::lock_guard<std::mutex> lock(recvMutex);
                hasRetiring = !retiringReceiveSessions.empty();
            }
            bool need = hasTrackerItems || hasRetiring || hotkeySuspendUntilMs || clockDeadlineMs || retryClipboardAtMs;
            callbacks.onTransferTimerNeeded(need);
        }

        void SyncPasteHotkey()
        {
            if (!stateMachine.IsRemoteFileIndexArmed()) historyStore->Disarm();
            if (!listenerHwnd) return;
            uint64_t nowMs = NowSteadyMs();
            bool temporarilySuspended = (hotkeySuspendUntilMs > 0 && nowMs < hotkeySuspendUntilMs);
            bool want = enabled && controlConnected && stateMachine.IsRemoteFileIndexArmed() && !temporarilySuspended;
            if (want == pasteHotkeyRegistered) return;
            if (want)
            {
                if (RegisterHotKey(listenerHwnd, kPasteHotkeyId, MOD_CONTROL | MOD_NOREPEAT, 'V') != FALSE)
                {
                    pasteHotkeyRegistered = true;
                }
                else
                {
                    MiDisplay::AppLogger::Shared().Warn(
                        "RegisterHotKey(Ctrl+V) failed err=" + std::to_string(GetLastError()),
                        MiDisplay::LogCategory::App);
                }
            }
            else
            {
                UnregisterHotKey(listenerHwnd, kPasteHotkeyId);
                pasteHotkeyRegistered = false;
            }
        }

        // 非阻塞回收已经运行完毕的工作线程（W6：绝不在 UI 线程同步阻塞 join 活跃传输）
        void ReapFinishedWorkers()
        {
            std::vector<std::shared_ptr<SendSession>> readySends;
            {
                std::lock_guard<std::mutex> lock(sendMutex);
                for (auto it = retiringSendSessions.begin(); it != retiringSendSessions.end();)
                {
                    if ((*it)->finished.load(std::memory_order_acquire))
                    {
                        readySends.push_back(std::move(*it));
                        it = retiringSendSessions.erase(it);
                    }
                    else
                    {
                        ++it;
                    }
                }
            }
            for (auto& s : readySends)
            {
                if (s->worker.joinable())
                {
                    if (s->worker.get_id() == std::this_thread::get_id()) s->worker.detach();
                    else s->worker.join();
                }
            }

            std::vector<std::shared_ptr<ReceiveSession>> readyRecvs;
            {
                std::lock_guard<std::mutex> lock(recvMutex);
                for (auto it = retiringReceiveSessions.begin(); it != retiringReceiveSessions.end();)
                {
                    if ((*it)->finished.load(std::memory_order_acquire))
                    {
                        readyRecvs.push_back(std::move(*it));
                        it = retiringReceiveSessions.erase(it);
                    }
                    else
                    {
                        ++it;
                    }
                }
            }
            for (auto& r : readyRecvs)
            {
                if (r->writerThread.joinable())
                {
                    if (r->writerThread.get_id() == std::this_thread::get_id()) r->writerThread.detach();
                    else r->writerThread.join();
                }
            }
        }

        void RetireSendSession(std::string const& transferId)
        {
            std::lock_guard<std::mutex> lock(sendMutex);
            auto it = sendSessions.find(transferId);
            if (it != sendSessions.end())
            {
                retiringSendSessions.push_back(std::move(it->second));
                sendSessions.erase(it);
            }
        }

        void RetireReceiveSession(std::string const& transferId, uint16_t streamId)
        {
            std::lock_guard<std::mutex> lock(recvMutex);
            std::shared_ptr<ReceiveSession> sess;
            auto itT = receiveSessionsByTransfer.find(transferId);
            if (itT != receiveSessionsByTransfer.end())
            {
                sess = std::move(itT->second);
                receiveSessionsByTransfer.erase(itT);
            }
            auto itS = receiveSessionsByStream.find(streamId);
            if (itS != receiveSessionsByStream.end())
            {
                if (!sess) sess = std::move(itS->second);
                receiveSessionsByStream.erase(itS);
            }
            if (sess)
            {
                retiringReceiveSessions.push_back(std::move(sess));
            }
        }

        void SignalSendCancelled(std::shared_ptr<SendSession> const& session)
        {
            if (!session) return;
            session->cancelled.store(true, std::memory_order_release);
            {
                std::lock_guard<std::mutex> cl(session->ctrlMutex);
                session->pendingOnResume.clear();
            }
            if (callbacks.purgeBulkStream)
            {
                (void)callbacks.purgeBulkStream(session->streamId, /*rejectFuture=*/true);
            }
            session->ctrlCv.notify_all();
        }

        void SignalReceiveAborted(std::shared_ptr<ReceiveSession> const& session, std::string const& reason)
        {
            if (!session) return;
            session->aborted.store(true, std::memory_order_release);
            {
                std::lock_guard<std::mutex> ql(session->queueMutex);
                session->closed = true;
                if (session->abortReason.empty()) session->abortReason = reason;
                session->queue.clear();
            }
            session->queueNotEmptyCv.notify_all();
            session->queueNotFullCv.notify_all();
        }

        void AbortAllSessionsAsync(std::string const& reason)
        {
            std::vector<std::shared_ptr<SendSession>> allSends;
            {
                std::lock_guard<std::mutex> lock(sendMutex);
                for (auto& [tid, sess] : sendSessions)
                {
                    allSends.push_back(sess);
                    retiringSendSessions.push_back(sess);
                }
                sendSessions.clear();
            }
            for (auto& s : allSends)
            {
                SignalSendCancelled(s);
            }

            std::vector<std::shared_ptr<ReceiveSession>> allRecvs;
            {
                std::lock_guard<std::mutex> lock(recvMutex);
                for (auto& [tid, sess] : receiveSessionsByTransfer)
                {
                    allRecvs.push_back(sess);
                    retiringReceiveSessions.push_back(sess);
                }
                receiveSessionsByTransfer.clear();
                receiveSessionsByStream.clear();
            }
            for (auto& r : allRecvs)
            {
                SignalReceiveAborted(r, reason);
            }
        }

        void JoinAllWorkersForShutdown()
        {
            AbortAllSessionsAsync("shutdown");

            std::vector<std::shared_ptr<SendSession>> allSends;
            {
                std::lock_guard<std::mutex> lock(sendMutex);
                allSends.swap(retiringSendSessions);
            }
            for (auto& s : allSends)
            {
                SignalSendCancelled(s);
                if (s->worker.joinable()) s->worker.join();
            }

            std::vector<std::shared_ptr<ReceiveSession>> allRecvs;
            {
                std::lock_guard<std::mutex> lock(recvMutex);
                allRecvs.swap(retiringReceiveSessions);
            }
            for (auto& r : allRecvs)
            {
                SignalReceiveAborted(r, "shutdown");
                if (r->writerThread.joinable()) r->writerThread.join();
            }
        }

        void JoinBlobSendThread()
        {
            std::thread toJoin;
            {
                std::lock_guard<std::mutex> lock(blobSendMutex);
                toJoin.swap(blobSendThread);
            }
            if (toJoin.joinable())
            {
                toJoin.join();
            }
        }

        void SendTransferControl(
            std::string const& transferId,
            std::string const& action,
            std::string const& reason,
            uint64_t bytesDone = 0,
            uint64_t totalBytes = 0) const
        {
            if (!callbacks.sendControlJson || transferId.empty()) return;
            ClipboardSync::FileTransferControlPayload ctrl{ transferId, action, reason, bytesDone, totalBytes };
            callbacks.sendControlJson(
                PeerProtocol::PeerMessageType::FileTransferControl,
                ClipboardSync::SerializeFileTransferControl(ctrl),
                0);
        }

        std::optional<std::vector<std::filesystem::path>> ValidatePullTokenAny(std::string_view token, uint64_t nowMs) const
        {
            {
                std::lock_guard<std::mutex> lock(tokenMutex);
                if (auto hit = fileTokenTable.Validate(token, nowMs))
                {
                    return hit;
                }
                if (auto dragHit = dragFileToken.Validate(token, nowMs))
                {
                    return dragHit;
                }
            }
            if (enabled)
            {
                return stateMachine.ValidatePullToken(token);
            }
            return std::nullopt;
        }

        void NotifyRemoteDragVisual(bool active, ClipboardSync::DragFileIconKind iconKind, int itemCount) const
        {
            if (callbacks.onRemoteDragVisualChanged)
            {
                callbacks.onRemoteDragVisualChanged(active, iconKind, itemCount);
            }
        }

        void CloseAfterSelfWrite()
        {
            DWORD seq = GetClipboardSequenceNumber();
            CloseClipboard();
            // CloseClipboard 可能补建系统格式。若另一进程已抢先复制，不得把它的序号标记为自写。
            DWORD const afterClose = GetClipboardSequenceNumber();
            if (afterClose && listenerHwnd && GetClipboardOwner() == listenerHwnd) seq = afterClose;
            stateMachine.RecordSelfWrite(seq);
        }

        bool WriteUnicodeTextToClipboard(std::wstring const& wide, bool fromPeer = true)
        {
            if (!OpenClipboardWithRetry(listenerHwnd)) return false;
            if (fromPeer && !CanApplyRemoteClipboard())
            {
                CloseClipboard();
                return false;
            }
            size_t bytes = (wide.size() + 1) * sizeof(wchar_t);
            HGLOBAL hMem = GlobalAlloc(GMEM_MOVEABLE, bytes);
            if (!hMem)
            {
                CloseClipboard();
                return false;
            }
            if (void* dst = GlobalLock(hMem))
            {
                std::memcpy(dst, wide.c_str(), bytes);
                GlobalUnlock(hMem);
                if (!EmptyClipboard() || !SetClipboardData(CF_UNICODETEXT, hMem))
                {
                    GlobalFree(hMem);
                    CloseClipboard();
                    return false;
                }
            }
            else
            {
                GlobalFree(hMem);
                CloseClipboard();
                return false;
            }
            CloseAfterSelfWrite();
            return true;
        }

        bool WritePngToClipboard(std::vector<uint8_t> const& pngBytes, bool fromPeer = true)
        {
            if (pngBytes.empty()) return false;
            HGLOBAL hDib = BuildDibFromPngBytes(pngBytes);
            HGLOBAL hPng = GlobalAlloc(GMEM_MOVEABLE, pngBytes.size());
            if (hPng)
            {
                if (void* dst = GlobalLock(hPng))
                {
                    std::memcpy(dst, pngBytes.data(), pngBytes.size());
                    GlobalUnlock(hPng);
                }
                else
                {
                    GlobalFree(hPng);
                    hPng = nullptr;
                }
            }
            if (!hDib && !hPng) return false;

            if (!OpenClipboardWithRetry(listenerHwnd))
            {
                if (hDib) GlobalFree(hDib);
                if (hPng) GlobalFree(hPng);
                return false;
            }
            if ((fromPeer && !CanApplyRemoteClipboard()) || !EmptyClipboard())
            {
                if (hDib) GlobalFree(hDib);
                if (hPng) GlobalFree(hPng);
                CloseClipboard();
                return false;
            }
            bool wrote = false;
            auto const& fmts = ClipboardFormats::Get();
            if (hPng && fmts.png != 0)
            {
                if (SetClipboardData(fmts.png, hPng)) wrote = true;
                else GlobalFree(hPng);
            }
            else if (hPng)
            {
                GlobalFree(hPng);
            }
            if (hDib)
            {
                if (SetClipboardData(CF_DIB, hDib)) wrote = true;
                else GlobalFree(hDib);
            }
            if (wrote) CloseAfterSelfWrite();
            else CloseClipboard();
            return wrote;
        }

        bool WriteFilesHdropToClipboard(std::vector<std::filesystem::path> const& paths)
        {
            if (paths.empty()) return false;
            std::wstring multiSz;
            for (auto const& p : paths)
            {
                std::wstring w = p.wstring();
                if (w.empty()) continue;
                multiSz.append(w);
                multiSz.push_back(L'\0');
            }
            if (multiSz.empty()) return false;
            multiSz.push_back(L'\0'); // 双 NUL 终止

            size_t totalBytes = sizeof(DROPFILES) + multiSz.size() * sizeof(wchar_t);
            HGLOBAL hDrop = GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, totalBytes);
            if (!hDrop) return false;

            auto* df = static_cast<DROPFILES*>(GlobalLock(hDrop));
            if (!df)
            {
                GlobalFree(hDrop);
                return false;
            }
            df->pFiles = sizeof(DROPFILES);
            df->fWide = TRUE;
            std::memcpy(reinterpret_cast<uint8_t*>(df) + sizeof(DROPFILES), multiSz.data(), multiSz.size() * sizeof(wchar_t));
            GlobalUnlock(hDrop);

            if (!OpenClipboardWithRetry(listenerHwnd))
            {
                GlobalFree(hDrop);
                return false;
            }
            if (!EmptyClipboard() || !SetClipboardData(CF_HDROP, hDrop))
            {
                GlobalFree(hDrop);
                CloseClipboard();
                return false;
            }
            CloseAfterSelfWrite();
            return true;
        }

        bool EmitBulkRaw(
            PeerProtocol::PeerMessageType msgType,
            uint8_t const* data,
            size_t len,
            uint16_t streamId,
            ClipboardSync::BulkPriority priority = ClipboardSync::BulkPriority::Auto) const
        {
            if (callbacks.sendBulkFrame)
            {
                return callbacks.sendBulkFrame(msgType, data, len, streamId, priority);
            }
            if (callbacks.sendBulkMessage)
            {
                return callbacks.sendBulkMessage(msgType, data, len, streamId);
            }
            return false;
        }

        void StartBlobSendAsync(uint64_t clock, std::string mime, std::vector<uint8_t> bytes)
        {
            if (!bulkConnected || (!callbacks.sendBulkFrame && !callbacks.sendBulkMessage) || bytes.empty()) return;
            JoinBlobSendThread();

            uint16_t streamId = AllocateBlobStreamId();
            std::string originHostId = stateMachine.LocalHostId();
            queuedBlobStream.store(streamId, std::memory_order_release);
            if (callbacks.unblockBulkStream) callbacks.unblockBulkStream(streamId);

            std::lock_guard<std::mutex> lock(blobSendMutex);
            blobSendThread = std::thread([this, clock, mime = std::move(mime), bytes = std::move(bytes),
                                          generation = historyStore->Generation(), stamp = NowEpochSec(),
                                          streamId, originHostId, session = controlSession, bulk = bulkSession]() mutable {
                auto valid = [&] {
                    return streamId == queuedBlobStream.load(std::memory_order_acquire) && IsCurrentSession(session, bulk);
                };
                if (!valid()) return;

                ClipboardSync::ClipboardBlobStartPayload start{};
                start.clock = clock;
                start.originHostId = originHostId;
                start.mime = mime;
                start.totalBytes = bytes.size();
                start.sha256 = ClipboardSync::Sha256Hex(bytes.data(), bytes.size());

                std::string startJson = ClipboardSync::SerializeClipboardBlobStart(start);
                if (!valid() || !EmitBulkRaw(
                        PeerProtocol::PeerMessageType::ClipboardBlobStart,
                        reinterpret_cast<uint8_t const*>(startJson.data()),
                        startJson.size(),
                        streamId,
                        ClipboardSync::BulkPriority::P0))
                {
                    return;
                }

                bool ok = true;
                size_t offset = 0;
                while (offset < bytes.size())
                {
                    if (!valid()) return;
                    size_t chunk = (std::min)(ClipboardSync::kChunkSizeBytes, bytes.size() - offset);
                    if (!EmitBulkRaw(
                            PeerProtocol::PeerMessageType::ClipboardBlobChunk,
                            bytes.data() + offset,
                            chunk,
                            streamId,
                            ClipboardSync::BulkPriority::P0))
                    {
                        ok = false;
                        break;
                    }
                    offset += chunk;
                }

                ClipboardSync::ClipboardBlobEndPayload end{ clock, ok };
                std::string endJson = ClipboardSync::SerializeClipboardBlobEnd(end);
                if (!valid()) return;
                bool const sent = EmitBulkRaw(
                    PeerProtocol::PeerMessageType::ClipboardBlobEnd,
                    reinterpret_cast<uint8_t const*>(endJson.data()),
                    endJson.size(),
                    streamId,
                    ClipboardSync::BulkPriority::P0);
                if (valid() && callbacks.removeBulkStream)
                {
                    callbacks.removeBulkStream(streamId);
                }
                if (ok && sent && valid() && RecordSharedBlob(mime, bytes, {}, stamp, true, generation)
                    && callbacks.onHistoryChanged) PostToTray(callbacks.onHistoryChanged);
            });
        }

        struct DetectedTarget
        {
            ClipboardSync::PasteTargetKind kind{ ClipboardSync::PasteTargetKind::OtherApp };
            std::wstring destDir;
        };

        struct DetectedDropTarget
        {
            DropTargetKind kind{ DropTargetKind::FallbackDefault };
            std::wstring destDir;
        };

        DetectedTarget DetectPasteTarget(bool forceDefaultDir) const
        {
            std::wstring fallback = defaultPasteDir.empty() ? DefaultPasteDirectoryPath() : defaultPasteDir;
            if (forceDefaultDir)
            {
                return { ClipboardSync::PasteTargetKind::OtherApp, fallback };
            }

            HWND fg = GetForegroundWindow();
            if (IsDesktopWindow(fg))
            {
                std::wstring desktop = QueryKnownFolderPath(FOLDERID_Desktop);
                if (!desktop.empty())
                {
                    return { ClipboardSync::PasteTargetKind::Desktop, desktop };
                }
            }
            if (IsExplorerWindow(fg))
            {
                if (auto folder = QueryActiveExplorerFolder(fg))
                {
                    return { ClipboardSync::PasteTargetKind::Explorer, *folder };
                }
            }
            return { ClipboardSync::PasteTargetKind::OtherApp, fallback };
        }

        // 目标端按鼠标落点坐标 (x, y) 精准识别目录（穿透 WS_EX_TRANSPARENT 浮标，支持前台与非焦点后台 Explorer）
        DetectedDropTarget DetectDropTargetAtPoint(POINT pt) const
        {
            std::wstring fallback = defaultPasteDir.empty() ? DefaultPasteDirectoryPath() : defaultPasteDir;
            HWND hitHwnd = WindowFromPoint(pt);
            if (!hitHwnd)
            {
                return { DropTargetKind::FallbackDefault, fallback };
            }
            HWND rootHwnd = GetAncestor(hitHwnd, GA_ROOT);
            if (!rootHwnd || IsTaskbarWindow(rootHwnd) || IsTaskbarWindow(hitHwnd))
            {
                return { DropTargetKind::FallbackDefault, fallback };
            }

            if (IsDesktopOrShellView(hitHwnd, rootHwnd))
            {
                std::wstring desktop = QueryKnownFolderPath(FOLDERID_Desktop);
                if (!desktop.empty())
                {
                    return { DropTargetKind::Desktop, desktop };
                }
                return { DropTargetKind::FallbackDefault, fallback };
            }

            if (IsExplorerWindow(rootHwnd))
            {
                if (auto folder = QueryActiveExplorerFolder(rootHwnd, pt))
                {
                    return { DropTargetKind::Explorer, *folder };
                }
                // 虚拟目录（此电脑 / 主页 / 图库 / 网络等）回退默认目录
                return { DropTargetKind::FallbackDefault, fallback };
            }

            // 其他普通应用（浏览器、终端、聊天软件等）回退默认目录
            return { DropTargetKind::FallbackDefault, fallback };
        }

        // 每路独立串行写盘工作线程：消费 ReceiveSession 的有界 16 帧队列，绝不阻塞 PeerLink Bulk 读线程
        void RunReceiveWriterLoop(std::shared_ptr<ReceiveSession> session)
        {
            auto formatDisplayErr = [](std::string const& reason) -> std::string {
                if (reason == "insufficient_space") return "目标磁盘剩余空间不足（需预留 16 MB）";
                if (reason == "sha256_mismatch") return "文件 SHA-256 校验失败，已自动清理";
                return "接收失败：" + reason;
            };

            auto failAndNotify = [&](std::string const& reason) {
                uint64_t done = session->receiver ? session->receiver->BytesDone() : 0;
                uint64_t tot = session->receiver ? session->receiver->TotalBytes() : 0;
                uint64_t nowMs = NowSteadyMs();
                uint64_t elapsedMs = (nowMs >= session->startedAtTick) ? (nowMs - session->startedAtTick) : 0;
                MiDisplay::AppLogger::Shared().Warn(
                    "[XFER #" + session->transferId + "] fail dir=rx reason=" + reason
                    + " done=" + std::to_string(done) + "/" + std::to_string(tot)
                    + " elapsed_ms=" + std::to_string(elapsedMs),
                    MiDisplay::LogCategory::Peer);
                if (session->receiver)
                {
                    session->receiver->AbortAndCleanup(reason);
                }
                session->aborted.store(true, std::memory_order_release);
                {
                    std::lock_guard<std::mutex> ql(session->queueMutex);
                    session->closed = true;
                    session->queue.clear();
                }
                session->queueNotFullCv.notify_all();

                RetireReceiveSession(session->transferId, session->streamId);
                SendTransferControl(session->transferId, "cancel", reason, done, tot);

                std::string tid = session->transferId;
                std::string displayErr = formatDisplayErr(reason);
                PostToTray([this, tid = std::move(tid), displayErr = std::move(displayErr)]() {
                    uint64_t now = NowSteadyMs();
                    bool updated = false;
                    {
                        std::lock_guard<std::mutex> lock(trackerMutex);
                        updated = multiTracker.MarkFailed(tid, now, displayErr);
                    }
                    SyncRustRemoveTransfer(tid);
                    if (updated) NotifyUi();
                });
            };

            while (!stopping.load(std::memory_order_acquire))
            {
                ReceiveQueuedFrame item{};
                {
                    std::unique_lock<std::mutex> ql(session->queueMutex);
                    session->queueNotEmptyCv.wait(ql, [&]() {
                        return !session->queue.empty()
                            || session->aborted.load(std::memory_order_acquire)
                            || session->closed
                            || stopping.load(std::memory_order_acquire);
                    });
                    if (session->aborted.load(std::memory_order_acquire) || stopping.load(std::memory_order_acquire))
                    {
                        break;
                    }
                    if (session->queue.empty())
                    {
                        if (session->closed) break;
                        continue;
                    }
                    item = std::move(session->queue.front());
                    session->queue.pop_front();
                }
                session->queueNotFullCv.notify_one();

                if (!session->receiver) break;
                std::string const& tid = session->transferId;

                if (item.msgType == PeerProtocol::PeerMessageType::FileStreamManifest)
                {
                    std::string_view json(reinterpret_cast<char const*>(item.payload.data()), item.payload.size());
                    auto mf = ClipboardSync::ParseFileStreamManifest(json);
                    if (!mf) continue;
                    bool const v3 = mf->fileChunkVersion == 3;
                    if ((v3 && !session->offeredRustChunks) || (session->rustChunks && *session->rustChunks != v3))
                    {
                        failAndNotify("invalid_chunk_version");
                        break;
                    }
                    session->rustChunks = v3;
                    MiDisplay::AppLogger::Shared().Info("[XFER #" + tid + "] rx fileChunkVersion=" +
                        std::to_string(mf->fileChunkVersion), MiDisplay::LogCategory::Peer);
                    if (!session->receiver->OnManifest(*mf))
                    {
                        std::string reason = session->receiver->ErrorReason();
                        if (reason.empty()) reason = "manifest_failed";
                        failAndNotify(reason);
                        break;
                    }
                    uint64_t done = session->receiver->BytesDone();
                    uint64_t tot = session->receiver->TotalBytes();
                    int filesDone = session->receiver->FilesDone();
                    int totalFiles = session->receiver->TotalFiles();
                    bool mfFinal = session->receiver->ManifestFinal();
                    uint64_t now = NowSteadyMs();
                    MiDisplay::AppLogger::Shared().Info(
                        "[XFER #" + tid + "] manifest dir=rx final=" + std::string(mfFinal ? "1" : "0")
                        + " files=" + std::to_string(totalFiles)
                        + " bytes=" + std::to_string(tot),
                        MiDisplay::LogCategory::Peer);
                    PostToTray([this, tid, now, done, tot, filesDone, totalFiles, mfFinal]() {
                        bool updated = false;
                        {
                            std::lock_guard<std::mutex> lock(trackerMutex);
                            updated = multiTracker.MarkManifestReceived(tid, now, done, tot, filesDone, totalFiles, mfFinal);
                        }
                        if (updated) NotifyUi();
                    });
                    continue;
                }

                if (item.msgType == PeerProtocol::PeerMessageType::FileTreeEntry)
                {
                    std::string_view json(reinterpret_cast<char const*>(item.payload.data()), item.payload.size());
                    auto te = ClipboardSync::ParseFileTreeEntry(json);
                    if (!te || !session->receiver->OnTreeEntry(*te))
                    {
                        std::string reason = session->receiver->ErrorReason();
                        if (reason.empty()) reason = "invalid_tree_entry";
                        failAndNotify(reason);
                        break;
                    }
                    uint64_t now = NowSteadyMs();
                    {
                        std::lock_guard<std::mutex> lock(trackerMutex);
                        multiTracker.TouchDataActivity(tid, now);
                    }
                    continue;
                }

                if (item.msgType == PeerProtocol::PeerMessageType::FileChunkData)
                {
                    // 暂停期间到达的 1~2 个在途分片照常写入 .midisplay-part 并累加 SHA-256（绝不丢片、绝不把状态改回 Running）
                    if (!session->rustChunks.has_value())
                    {
                        failAndNotify("missing_manifest");
                        break;
                    }
                    if (*session->rustChunks)
                    {
                        std::vector<uint8_t> decoded;
                        if (!TransformRustFileChunk(item.payload, true, decoded))
                        {
                            failAndNotify("invalid_chunk");
                            break;
                        }
                        item.payload.swap(decoded);
                    }
                    if (!session->receiver->OnChunkData(item.payload.data(), item.payload.size()))
                    {
                        std::string reason = session->receiver->ErrorReason();
                        if (reason.empty()) reason = "chunk_write_failed";
                        failAndNotify(reason);
                        break;
                    }

                    uint64_t now = NowSteadyMs();
                    {
                        std::lock_guard<std::mutex> lock(trackerMutex);
                        multiTracker.TouchDataActivity(tid, now);
                    }

                    bool const pausedNow = session->paused.load(std::memory_order_acquire);
                    if (!pausedNow && now >= session->lastThroughputLogMs && (now - session->lastThroughputLogMs) >= 5000ull)
                    {
                        session->lastThroughputLogMs = now;
                        uint64_t doneLog = session->receiver->BytesDone();
                        uint64_t totLog = session->receiver->TotalBytes();
                        int filesDoneLog = session->receiver->FilesDone();
                        int totalFilesLog = session->receiver->TotalFiles();
                        uint64_t elapsedMs = (now >= session->startedAtTick) ? (now - session->startedAtTick) : 1;
                        MiDisplay::AppLogger::Shared().Info(
                            "[XFER #" + tid + "] progress dir=rx done=" + std::to_string(doneLog)
                            + "/" + std::to_string(totLog)
                            + " files=" + std::to_string(filesDoneLog) + "/" + std::to_string(totalFilesLog)
                            + " rate=" + ClipboardSync::FormatTransferMbps(doneLog, elapsedMs) + "MB/s",
                            MiDisplay::LogCategory::Peer);
                    }
                    if (pausedNow)
                    {
                        uint64_t done = session->receiver->BytesDone();
                        uint64_t tot = session->receiver->TotalBytes();
                        int filesDone = session->receiver->FilesDone();
                        int totalFiles = session->receiver->TotalFiles();
                        bool mfFinal = session->receiver->ManifestFinal();
                        PostToTray([this, tid, now, done, tot, filesDone, totalFiles, mfFinal]() {
                            bool updated = false;
                            {
                                std::lock_guard<std::mutex> lock(trackerMutex);
                                updated = multiTracker.Update(tid, now, done, tot, filesDone, totalFiles, mfFinal);
                            }
                            if (updated)
                            {
                                SyncRustUpsertTransfer(tid, totalFiles > 0 ? static_cast<uint32_t>(totalFiles) : 1u, done, tot);
                                NotifyUi();
                            }
                        });
                    }
                    else if (now >= session->lastProgressFeedbackMs
                        && (now - session->lastProgressFeedbackMs) >= ClipboardSync::kProgressFeedbackIntervalMs)
                    {
                        session->lastProgressFeedbackMs = now;
                        uint64_t done = session->receiver->BytesDone();
                        uint64_t tot = session->receiver->TotalBytes();
                        int filesDone = session->receiver->FilesDone();
                        int totalFiles = session->receiver->TotalFiles();
                        bool mfFinal = session->receiver->ManifestFinal();

                        SendTransferControl(tid, "progress", "", done, tot);

                        PostToTray([this, tid, now, done, tot, filesDone, totalFiles, mfFinal]() {
                            bool updated = false;
                            {
                                std::lock_guard<std::mutex> lock(trackerMutex);
                                updated = multiTracker.Update(tid, now, done, tot, filesDone, totalFiles, mfFinal);
                            }
                            if (updated)
                            {
                                SyncRustUpsertTransfer(tid, totalFiles > 0 ? static_cast<uint32_t>(totalFiles) : 1u, done, tot);
                                NotifyUi();
                            }
                        });
                    }
                    continue;
                }

                if (item.msgType == PeerProtocol::PeerMessageType::FileStreamEnd)
                {
                    std::string_view json(reinterpret_cast<char const*>(item.payload.data()), item.payload.size());
                    auto se = ClipboardSync::ParseFileStreamEnd(json);
                    if (!se || !session->receiver->OnStreamEnd(*se))
                    {
                        std::string reason = session->receiver->ErrorReason();
                        if (reason.empty()) reason = "stream_end_failed";
                        failAndNotify(reason);
                        break;
                    }

                    if (se->scope == "transfer" && session->receiver->IsCompleted())
                    {
                        uint64_t done = session->receiver->BytesDone();
                        uint64_t tot = (std::max)(session->receiver->TotalBytes(), done);
                        int filesDone = session->receiver->FilesDone();
                        int dirsDone = session->receiver->DirsDone();
                        int renames = session->receiver->CollisionRenameCount();
                        std::string exts = session->receiver->TopExtensionsSummary();
                        uint64_t endNow = NowSteadyMs();
                        uint64_t elapsedMs = (endNow >= session->startedAtTick) ? (endNow - session->startedAtTick) : 0;
                        MiDisplay::AppLogger::Shared().Info(
                            "[XFER #" + tid + "] complete dir=rx files=" + std::to_string(filesDone)
                            + " dirs=" + std::to_string(dirsDone)
                            + " bytes=" + std::to_string(done)
                            + " elapsed_ms=" + std::to_string(elapsedMs)
                            + " avg=" + ClipboardSync::FormatTransferMbps(done, elapsedMs) + "MB/s"
                            + " renames=" + std::to_string(renames)
                            + " exts=" + exts,
                            MiDisplay::LogCategory::Peer);
                        auto finalized = session->receiver->FinalizedPaths();
                        auto targetKind = session->targetKind;
                        bool const isDragDrop = session->isDragDrop;
                        bool const isFallbackDefault = session->isDropFallbackToDefault;

                        RetireReceiveSession(tid, session->streamId);
                        SendTransferControl(tid, "complete_ack", "", done, tot);

                        std::string firstPathUtf8 = finalized.empty() ? std::string{} : ClipboardSync::FsPathToUtf8(finalized.front());
                        PostToTray([this, tid, done, tot, filesDone, dirsDone, targetKind, isDragDrop, isFallbackDefault,
                                    preview = session->preview, finalized = std::move(finalized), firstPathUtf8 = std::move(firstPathUtf8)]() {
                            uint64_t now = NowSteadyMs();
                            bool under250 = false;
                            bool marked = false;
                            {
                                std::lock_guard<std::mutex> lock(trackerMutex);
                                // W5: 仅当槽位仍在未终结态且未进墓碑表才允许置完成
                                if (multiTracker.IsOngoing(tid) && !multiTracker.IsTombstoned(tid, now))
                                {
                                    multiTracker.Update(tid, now, done, tot, filesDone, filesDone, true);
                                    marked = multiTracker.MarkCompleted(tid, now, firstPathUtf8, isDragDrop && isFallbackDefault, &under250);
                                }
                            }
                            if (marked)
                            {
                                SyncRustRemoveTransfer(tid);
                                // 每路独立 < 250ms 小文件直贴聊天/任意应用（仅常规 Ctrl+V；跨设备拖拽绝不篡改系统剪贴板）
                                if (!isDragDrop && targetKind == ClipboardSync::PasteTargetKind::OtherApp && under250 && !finalized.empty())
                                {
                                    if (WriteFilesHdropToClipboard(finalized))
                                    {
                                        hotkeySuspendUntilMs = now + 180;
                                        SyncPasteHotkey();
                                        InjectSyntheticCtrlV();
                                    }
                                }
                                if (!isDragDrop && filesDone == 1 && dirsDone == 0 && finalized.size() == 1
                                    && preview.Matches(controlSession, bulkSession)
                                    && IsCurrentSession(preview.control, preview.bulk))
                                    PreviewHistory(preview.id, finalized.front().wstring());
                                NotifyUi();
                            }
                        });
                        break;
                    }
                    continue;
                }
            }

            // 退出前确保未完成的暂存 .midisplay-part 被彻底清理
            if (session->receiver && !session->receiver->IsCompleted())
            {
                std::string reason;
                {
                    std::lock_guard<std::mutex> ql(session->queueMutex);
                    reason = session->abortReason.empty() ? "aborted" : session->abortReason;
                }
                session->receiver->AbortAndCleanup(reason);
            }
            RetireReceiveSession(session->transferId, session->streamId);
            session->finished.store(true, std::memory_order_release);
        }

        bool StartReceiveSession(
            std::string const& token,
            std::wstring const& headlineW,
            ClipboardSync::PasteTargetKind pasteKind,
            std::wstring const& destDir,
            int initialItemCount,
            uint64_t knownBytes,
            bool hasDirectories,
            bool isDragDrop,
            bool isFallbackDefault,
            std::string const& logContext,
            ClipboardHistoryStore::FilePreview preview = {})
        {
            if (!controlConnected || !bulkConnected || token.empty())
            {
                return false;
            }

            uint64_t nowMs = NowSteadyMs();
            std::string transferId = ClipboardSync::GenerateTransferId();
            uint16_t streamId = AllocateStreamId();
            uint32_t slotId = 0;

            {
                std::lock_guard<std::mutex> lock(trackerMutex);
                if (!multiTracker.CanStartReceive())
                {
                    MiDisplay::AppLogger::Shared().Warn(
                        "[TRANSFER] reject new receive (" + logContext + "): concurrency limit reached (activeRecv="
                        + std::to_string(multiTracker.ActiveReceiveCount())
                        + ", totalOngoing=" + std::to_string(multiTracker.OngoingCount()) + ")",
                        MiDisplay::LogCategory::App);
                    return false;
                }
                slotId = multiTracker.Begin(
                    transferId,
                    ClipboardSync::TransferDirection::Receiving,
                    Util::WideToUtf8(headlineW),
                    pasteKind,
                    Util::WideToUtf8(destDir),
                    nowMs,
                    (std::max)(1, initialItemCount),
                    knownBytes,
                    !hasDirectories,
                    isDragDrop);
            }
            if (slotId == 0) return false;
            SyncRustUpsertTransfer(
                transferId,
                static_cast<uint32_t>((std::max)(1, initialItemCount)),
                0u,
                knownBytes);

            std::error_code dirEc;
            std::filesystem::create_directories(std::filesystem::path(destDir), dirEc);

            auto session = std::make_shared<ReceiveSession>();
            session->transferId = transferId;
            session->streamId = streamId;
            session->slotId = slotId;
            {
                std::lock_guard<std::mutex> lock(rustBridgeMutex);
                session->offeredRustChunks = transferEngineBackend == TransferEngineBackend::RustCoreV3
                    && rustBridge.IsInitialized()
                    && rustBridge.NegotiateProtocol(kCapFilePullStream) == NegotiatedTransferProtocol::V3RustBlake3Lz4;
            }
            session->targetKind = pasteKind;
            session->isDragDrop = isDragDrop;
            session->isDropFallbackToDefault = isFallbackDefault;
            session->preview = preview;
            session->destDir = destDir;
            session->startedAtTick = nowMs;
            session->lastProgressFeedbackMs = nowMs;
            session->lastThroughputLogMs = nowMs;
            session->receiver = std::make_unique<ClipboardSync::FileTransferReceiver>(
                transferId,
                std::filesystem::path(destDir),
                /*sanitizeForWindows=*/true,
                &QueryWin32FreeDiskSpace,
                &destRenameMutex);

            MiDisplay::AppLogger::Shared().Info(
                "[XFER #" + transferId + "] start dir=rx items=" + std::to_string((std::max)(1, initialItemCount))
                + " bytes=" + std::to_string(knownBytes)
                + " has_dirs=" + std::string(hasDirectories ? "1" : "0")
                + " drag=" + std::string(isDragDrop ? "1" : "0")
                + " ctx=" + logContext,
                MiDisplay::LogCategory::Peer);

            {
                std::lock_guard<std::mutex> lock(recvMutex);
                receiveSessionsByStream[streamId] = session;
                receiveSessionsByTransfer[transferId] = session;
            }

            session->writerThread = std::thread([this, session]() {
                RunReceiveWriterLoop(session);
            });

            ClipboardSync::FilePullRequestPayload req{};
            req.transferId = transferId;
            req.token = token;
            req.streamId = streamId;
            req.targetOs = "windows";
            req.fileChunkVersion = session->offeredRustChunks ? 3 : 2;
            bool sent = false;
            if (callbacks.sendControlJson)
            {
                sent = callbacks.sendControlJson(
                    PeerProtocol::PeerMessageType::FilePullRequest,
                    ClipboardSync::SerializeFilePullRequest(req),
                    0);
            }
            if (!sent)
            {
                MiDisplay::AppLogger::Shared().Warn(
                    "[XFER #" + transferId + "] fail dir=rx reason=send_pull_request_failed done=0/" + std::to_string(knownBytes),
                    MiDisplay::LogCategory::Peer);
                RetireReceiveSession(transferId, streamId);
                SignalReceiveAborted(session, "send_pull_request_failed");
                {
                    std::lock_guard<std::mutex> lock(trackerMutex);
                    multiTracker.MarkFailed(transferId, NowSteadyMs(), "无法发送文件拉取请求");
                }
                SyncRustRemoveTransfer(transferId);
                NotifyUi();
                return false;
            }

            NotifyUi();
            return true;
        }

        void TriggerDragDropReceive(
            ClipboardSync::DragSessionSyncPayload const& drag,
            DetectedDropTarget const& dropTarget)
        {
            if (!controlConnected || !bulkConnected || drag.token.empty())
            {
                return;
            }

            std::wstring headlineW = FormatDragHeadline(drag);
            ClipboardSync::PasteTargetKind pasteKind =
                (dropTarget.kind == DropTargetKind::Desktop)
                ? ClipboardSync::PasteTargetKind::Desktop
                : ((dropTarget.kind == DropTargetKind::Explorer)
                    ? ClipboardSync::PasteTargetKind::Explorer
                    : ClipboardSync::PasteTargetKind::OtherApp);
            bool const isFallback = (dropTarget.kind == DropTargetKind::FallbackDefault);
            std::string kindTag = (dropTarget.kind == DropTargetKind::Desktop)
                ? "desktop"
                : ((dropTarget.kind == DropTargetKind::Explorer) ? "explorer" : "fallback_default");

            MiDisplay::AppLogger::Shared().Info(
                "[DRAG-DROP] pull_start dragId=" + drag.dragId
                + " target=" + kindTag
                + " dest=" + Util::WideToUtf8(dropTarget.destDir)
                + " count=" + std::to_string((std::max)(1, drag.itemCount))
                + " knownBytes=" + std::to_string(drag.knownBytes),
                MiDisplay::LogCategory::App);

            if (!StartReceiveSession(
                    drag.token,
                    headlineW,
                    pasteKind,
                    dropTarget.destDir,
                    (std::max)(1, drag.itemCount),
                    drag.knownBytes,
                    drag.hasDirectories,
                    /*isDragDrop=*/true,
                    isFallback,
                    "drag:" + drag.dragId))
            {
                MiDisplay::AppLogger::Shared().Warn(
                    "[DRAG-DROP] pull_start_failed dragId=" + drag.dragId
                    + " target=" + kindTag
                    + " dest=" + Util::WideToUtf8(dropTarget.destDir),
                    MiDisplay::LogCategory::App);
            }
        }

        void TriggerPaste(bool forceDefaultDir, std::wstring const& overrideDestDir = {})
        {
            if (!enabled || !controlConnected || !bulkConnected) return;
            auto const& armedOpt = stateMachine.ArmedRemoteIndex();
            if (!armedOpt.has_value() || armedOpt->cleared || armedOpt->token.empty()) return;

            DetectedTarget target = !overrideDestDir.empty()
                ? DetectedTarget{ ClipboardSync::PasteTargetKind::OtherApp, overrideDestDir }
                : DetectPasteTarget(forceDefaultDir);
            std::wstring headlineW = FormatIndexHeadline(*armedOpt);
            (void)StartReceiveSession(
                armedOpt->token,
                headlineW,
                target.kind,
                target.destDir,
                armedOpt->itemCount,
                armedOpt->knownBytes,
                armedOpt->hasDirectories,
                /*isDragDrop=*/false,
                /*isFallbackDefault=*/false,
                "paste",
                historyStore->BindFilePreview(*armedOpt, controlSession, bulkSession));
        }

        bool ApplyPause(std::string const& transferId, std::string const& reason, bool notifyPeer)
        {
            uint64_t now = NowSteadyMs();
            std::optional<ClipboardSync::TransferSnapshot> snapOpt;
            {
                std::lock_guard<std::mutex> lock(trackerMutex);
                snapOpt = multiTracker.FindSnapshot(transferId);
                if (!snapOpt || snapOpt->phase != ClipboardSync::TransferPhase::Running)
                {
                    return false;
                }
                if (!multiTracker.Pause(transferId, now))
                {
                    return false;
                }
            }

            if (snapOpt->direction == ClipboardSync::TransferDirection::Sending)
            {
                std::shared_ptr<SendSession> sess;
                {
                    std::lock_guard<std::mutex> lock(sendMutex);
                    auto it = sendSessions.find(transferId);
                    if (it != sendSessions.end()) sess = it->second;
                }
                if (sess)
                {
                    {
                        std::lock_guard<std::mutex> cl(sess->ctrlMutex);
                        sess->paused.store(true, std::memory_order_release);
                        if (callbacks.purgeBulkStream)
                        {
                            auto purged = callbacks.purgeBulkStream(sess->streamId, /*rejectFuture=*/true);
                            for (auto& f : purged)
                            {
                                sess->pendingOnResume.push_back(std::move(f));
                            }
                        }
                    }
                    sess->ctrlCv.notify_all();
                }
            }
            else if (snapOpt->direction == ClipboardSync::TransferDirection::Receiving)
            {
                std::shared_ptr<ReceiveSession> sess;
                {
                    std::lock_guard<std::mutex> lock(recvMutex);
                    auto it = receiveSessionsByTransfer.find(transferId);
                    if (it != receiveSessionsByTransfer.end()) sess = it->second;
                }
                if (sess)
                {
                    sess->paused.store(true, std::memory_order_release);
                }
            }

            if (notifyPeer)
            {
                SendTransferControl(
                    transferId,
                    "pause",
                    reason.empty() ? "user_paused" : reason,
                    snapOpt->bytesDone,
                    snapOpt->totalBytes);
            }
            MiDisplay::AppLogger::Shared().Info(
                "[XFER #" + transferId + "] pause dir="
                + std::string(snapOpt->direction == ClipboardSync::TransferDirection::Sending ? "tx" : "rx")
                + " reason=" + (reason.empty() ? "user_paused" : reason)
                + " done=" + std::to_string(snapOpt->bytesDone) + "/" + std::to_string(snapOpt->totalBytes),
                MiDisplay::LogCategory::Peer);
            NotifyUi();
            return true;
        }

        bool ApplyResume(std::string const& transferId, std::string const& reason, bool notifyPeer)
        {
            uint64_t now = NowSteadyMs();
            std::optional<ClipboardSync::TransferSnapshot> snapOpt;
            {
                std::lock_guard<std::mutex> lock(trackerMutex);
                snapOpt = multiTracker.FindSnapshot(transferId);
                if (!snapOpt || snapOpt->phase != ClipboardSync::TransferPhase::Paused)
                {
                    return false;
                }
                if (!multiTracker.Resume(transferId, now))
                {
                    return false;
                }
            }

            if (snapOpt->direction == ClipboardSync::TransferDirection::Sending)
            {
                std::shared_ptr<SendSession> sess;
                {
                    std::lock_guard<std::mutex> lock(sendMutex);
                    auto it = sendSessions.find(transferId);
                    if (it != sendSessions.end()) sess = it->second;
                }
                if (sess)
                {
                    {
                        std::lock_guard<std::mutex> cl(sess->ctrlMutex);
                        if (callbacks.unblockBulkStream)
                        {
                            callbacks.unblockBulkStream(sess->streamId);
                        }
                        sess->paused.store(false, std::memory_order_release);
                    }
                    sess->ctrlCv.notify_all();
                }
            }
            else if (snapOpt->direction == ClipboardSync::TransferDirection::Receiving)
            {
                std::shared_ptr<ReceiveSession> sess;
                {
                    std::lock_guard<std::mutex> lock(recvMutex);
                    auto it = receiveSessionsByTransfer.find(transferId);
                    if (it != receiveSessionsByTransfer.end()) sess = it->second;
                }
                if (sess)
                {
                    sess->paused.store(false, std::memory_order_release);
                }
            }

            if (notifyPeer)
            {
                SendTransferControl(
                    transferId,
                    "resume",
                    reason.empty() ? "user_resumed" : reason,
                    snapOpt->bytesDone,
                    snapOpt->totalBytes);
            }
            MiDisplay::AppLogger::Shared().Info(
                "[XFER #" + transferId + "] resume dir="
                + std::string(snapOpt->direction == ClipboardSync::TransferDirection::Sending ? "tx" : "rx")
                + " reason=" + (reason.empty() ? "user_resumed" : reason)
                + " done=" + std::to_string(snapOpt->bytesDone) + "/" + std::to_string(snapOpt->totalBytes),
                MiDisplay::LogCategory::Peer);
            NotifyUi();
            return true;
        }

        bool ApplyCancel(std::string const& transferId, std::string const& reason, bool notifyPeer)
        {
            uint64_t now = NowSteadyMs();
            std::optional<ClipboardSync::TransferSnapshot> snapOpt;
            {
                std::lock_guard<std::mutex> lock(trackerMutex);
                snapOpt = multiTracker.FindSnapshot(transferId);
                if (!snapOpt || !ClipboardSync::IsOngoing(snapOpt->phase))
                {
                    return false;
                }
            }

            if (notifyPeer)
            {
                SendTransferControl(
                    transferId,
                    "cancel",
                    reason.empty() ? "user_cancelled" : reason,
                    snapOpt->bytesDone,
                    snapOpt->totalBytes);
            }

            if (snapOpt->direction == ClipboardSync::TransferDirection::Sending)
            {
                std::shared_ptr<SendSession> sess;
                {
                    std::lock_guard<std::mutex> lock(sendMutex);
                    auto it = sendSessions.find(transferId);
                    if (it != sendSessions.end())
                    {
                        sess = it->second;
                        retiringSendSessions.push_back(sess);
                        sendSessions.erase(it);
                    }
                }
                // W3: 立即从 sendSessions 摘除、PurgeBulkStream、唤醒挂起线程，且绝不补发 0x29 FileStreamEnd(ok=false)
                SignalSendCancelled(sess);
            }
            else if (snapOpt->direction == ClipboardSync::TransferDirection::Receiving)
            {
                std::shared_ptr<ReceiveSession> sess;
                {
                    std::lock_guard<std::mutex> lock(recvMutex);
                    auto it = receiveSessionsByTransfer.find(transferId);
                    if (it != receiveSessionsByTransfer.end())
                    {
                        sess = it->second;
                        receiveSessionsByStream.erase(sess->streamId);
                        receiveSessionsByTransfer.erase(it);
                        retiringReceiveSessions.push_back(sess);
                    }
                }
                SignalReceiveAborted(sess, reason.empty() ? "user_cancelled" : reason);
            }

            {
                std::lock_guard<std::mutex> lock(trackerMutex);
                if (!notifyPeer && reason == "insufficient_space")
                {
                    multiTracker.MarkFailed(transferId, now, "对端磁盘空间不足");
                }
                else if (!notifyPeer && reason == "bulk_disconnected")
                {
                    multiTracker.MarkFailed(transferId, now, "传输通道已断开");
                }
                else if (!notifyPeer && reason == "invalid_or_expired_token")
                {
                    multiTracker.MarkFailed(transferId, now, "文件拉取令牌已过期");
                }
                else if (!notifyPeer && reason == "too_many_transfers")
                {
                    multiTracker.MarkFailed(transferId, now, "并发传输数量已达上限");
                }
                else if (!notifyPeer && !reason.empty() && reason != "user_cancelled" && reason != "peer_cancelled")
                {
                    multiTracker.MarkFailed(transferId, now, "传输已取消");
                }
                else
                {
                    multiTracker.MarkCancelled(transferId, now);
                }
            }
            SyncRustCancelTransfer(transferId);

            std::string const safeReason = reason.empty() ? "user_cancelled" : reason;
            bool const isFailureReason = !notifyPeer && !reason.empty()
                && reason != "user_cancelled" && reason != "peer_cancelled";
            MiDisplay::AppLogger::Shared().Warn(
                "[XFER #" + transferId + "] " + std::string(isFailureReason ? "fail" : "cancel")
                + " dir=" + std::string(snapOpt->direction == ClipboardSync::TransferDirection::Sending ? "tx" : "rx")
                + " reason=" + safeReason
                + " done=" + std::to_string(snapOpt->bytesDone) + "/" + std::to_string(snapOpt->totalBytes),
                MiDisplay::LogCategory::Peer);

            NotifyUi();
            return true;
        }
    };

    Manager::Manager() : m_impl(std::make_unique<Impl>()) {}
    Manager::~Manager() { Stop(); }

    void Manager::Start(
        HWND listenerHwnd,
        std::string localHostId,
        bool enabled,
        std::wstring defaultPasteDir,
        Callbacks callbacks)
    {
        m_impl->listenerHwnd = listenerHwnd;
        m_impl->PublishClipboardPreference(enabled);
        m_impl->defaultPasteDir = defaultPasteDir.empty() ? DefaultPasteDirectoryPath() : std::move(defaultPasteDir);
        m_impl->callbacks = std::move(callbacks);
        {
            std::lock_guard<std::mutex> lock(m_impl->rustBridgeMutex);
            m_impl->transferEngineBackend = ResolveTransferEngineBackendFromEnv();
            m_impl->localHostIdUtf8 = localHostId;
        }
        m_impl->stateMachine.SetLocalHostId(std::move(localHostId));
        // Bootstrap the next write for older peers that cannot advertise a clock.
        // Never use wall time to order received content.
        auto const epoch = std::chrono::system_clock::now().time_since_epoch();
        m_impl->stateMachine.ObserveClock(std::chrono::duration_cast<std::chrono::milliseconds>(epoch).count());
        m_impl->SyncRustClipboardEnabled(m_impl->enabled);
        m_impl->stopping.store(false, std::memory_order_release);

        if (m_impl->listenerHwnd && !m_impl->listenerRegistered)
        {
            if (AddClipboardFormatListener(m_impl->listenerHwnd) != FALSE)
            {
                m_impl->listenerRegistered = true;
            }
            else
            {
                MiDisplay::AppLogger::Shared().Warn(
                    "AddClipboardFormatListener failed err=" + std::to_string(GetLastError()),
                    MiDisplay::LogCategory::App);
            }
        }
        m_impl->SyncPasteHotkey();
    }

    void Manager::Stop()
    {
        if (!m_impl || m_impl->stopping.exchange(true, std::memory_order_acq_rel)) return;
        m_impl->enabledEpoch.store(0, std::memory_order_release);
        m_impl->controlConnected = m_impl->bulkConnected = false;
        m_impl->controlSession = m_impl->bulkSession = 0;
        m_impl->ResetClipboardGate();
        m_impl->ResetClipboardBlobs();
        if (m_impl->callbacks.onTransferTimerNeeded) m_impl->callbacks.onTransferTimerNeeded(false);
        m_impl->JoinAllWorkersForShutdown();
        m_impl->JoinBlobSendThread();
        {
            std::lock_guard<std::mutex> lock(m_impl->tokenMutex);
            m_impl->fileTokenTable.RevokeAll();
            m_impl->dragFileToken.Revoke();
        }
        {
            std::lock_guard<std::mutex> lock(m_impl->trackerMutex);
            m_impl->multiTracker.ClearAll();
        }
        m_impl->historyStore->SyncOwner(std::string{}, false);
        m_impl->ShutdownRustBridge();
        if (m_impl->activeRemoteDrag.has_value())
        {
            m_impl->activeRemoteDrag.reset();
            m_impl->NotifyRemoteDragVisual(false, ClipboardSync::DragFileIconKind::Generic, 0);
        }
        if (m_impl->listenerHwnd)
        {
            if (m_impl->pasteHotkeyRegistered)
            {
                UnregisterHotKey(m_impl->listenerHwnd, kPasteHotkeyId);
                m_impl->pasteHotkeyRegistered = false;
            }
            if (m_impl->listenerRegistered)
            {
                RemoveClipboardFormatListener(m_impl->listenerHwnd);
                m_impl->listenerRegistered = false;
            }
        }
        m_impl->listenerHwnd = nullptr;
    }

    void Manager::SetEnabled(bool enabled)
    {
        if (m_impl->enabled == enabled || m_impl->stopping.load(std::memory_order_acquire)) return;
        uint64_t const epoch = m_impl->PublishClipboardPreference(enabled);
        m_impl->ResetClipboardGate(epoch);
        m_impl->ResetClipboardBlobs();
        if (enabled && m_impl->controlConnected && m_impl->callbacks.requestClipboardClock)
            m_impl->callbacks.requestClipboardClock(epoch);
        m_impl->SyncRustClipboardEnabled(enabled);
        if (!enabled)
        {
            m_impl->stateMachine.DisarmRemoteIndex();
            m_impl->SyncRustClearRemoteFileIndex();
            if (m_impl->historyStore->SyncOwnerInternal(std::string{}, false))
            {
                m_impl->NotifyHistoryChanged();
            }
            auto snaps = GetTransferSnapshots();
            for (auto const& s : snaps)
            {
                if (ClipboardSync::IsOngoing(s.phase))
                {
                    CancelTransfer(s.transferId, "user_cancelled");
                }
            }
        }
        m_impl->SyncPasteHotkey();
        m_impl->NotifyUi();
    }

    void Manager::SetDefaultPasteDirectory(std::wstring dir)
    {
        m_impl->defaultPasteDir = dir.empty() ? DefaultPasteDirectoryPath() : std::move(dir);
    }

    void Manager::SetPeerConnectionState(bool controlConnected, bool bulkConnected, std::string peerOs,
                                         uint64_t controlSessionGeneration, uint64_t bulkSessionGeneration)
    {
        if (m_impl->stopping.load(std::memory_order_acquire)) return;
        bool const wasControlConnected = m_impl->controlConnected;
        bool const wasBulkConnected = m_impl->bulkConnected;
        bool const replaced = wasControlConnected && controlConnected
            && m_impl->controlSession != controlSessionGeneration;
        bool const bulkChanged = wasBulkConnected && (!bulkConnected || m_impl->bulkSession != bulkSessionGeneration);
        m_impl->controlSession = controlConnected ? controlSessionGeneration : 0;
        m_impl->bulkSession = bulkConnected ? bulkSessionGeneration : 0;
        m_impl->controlConnected = controlConnected;
        m_impl->bulkConnected = bulkConnected;
        if (!peerOs.empty()) m_impl->peerOs = std::move(peerOs);
        if (replaced || wasControlConnected != controlConnected)
        {
            m_impl->ResetClipboardGate();
            if (replaced)
            {
                m_impl->stateMachine.DisarmRemoteIndex();
                m_impl->SyncRustClearRemoteFileIndex();
            }
        }
        if (replaced || wasControlConnected != controlConnected) m_impl->ResetClipboardBlobs();
        else if (bulkChanged) m_impl->ResetClipboardBlobs(true);
        if (!wasBulkConnected && bulkConnected && m_impl->waitingBulkSequence)
        {
            bool const expired = NowSteadyMs() >= m_impl->retryClipboardAtMs;
            m_impl->retryClipboardAtMs = 0;
            if (expired) m_impl->waitingBulkSequence = 0;
            else HandleClipboardUpdate();
        }

        // W1: 只要 bulkConnected 变为 false（即使 Control 仍在线）或 Control 断连，
        // 立即中止所有活跃与已暂停的收发会话、清理 .midisplay-part 并转入 Failed
        bool const bulkDropped = (wasBulkConnected && !bulkConnected);
        bool const ctrlDropped = (wasControlConnected && !controlConnected);
        if (bulkDropped || ctrlDropped)
        {
            uint64_t now = NowSteadyMs();
            std::string const reason = ctrlDropped ? "peer_disconnected" : "bulk_disconnected";
            std::string const displayErr = ctrlDropped ? "对端连接已断开" : "传输通道已断开";

            m_impl->AbortAllSessionsAsync(reason);
            size_t ongoingCount = 0;
            std::vector<std::string> failedTransfers;
            {
                std::lock_guard<std::mutex> lock(m_impl->trackerMutex);
                ongoingCount = m_impl->multiTracker.OngoingCount();
                failedTransfers = m_impl->multiTracker.FailAllOngoing(now, displayErr);
            }
            for (auto const& tid : failedTransfers)
            {
                m_impl->SyncRustRemoveTransfer(tid);
            }
            if (ongoingCount > 0)
            {
                MiDisplay::AppLogger::Shared().Warn(
                    "[XFER] disconnect reason=" + reason + " aborted_ongoing=" + std::to_string(ongoingCount),
                    MiDisplay::LogCategory::Peer);
            }
        }

        if (ctrlDropped)
        {
            m_impl->stateMachine.DisarmRemoteIndex();
            m_impl->SyncRustClearRemoteFileIndex();
            if (m_impl->historyStore->SyncOwnerInternal(std::string{}, false))
            {
                m_impl->NotifyHistoryChanged();
            }
            {
                std::lock_guard<std::mutex> lock(m_impl->tokenMutex);
                m_impl->dragFileToken.Revoke();
                m_impl->fileTokenTable.RevokeDrag();
            }
            if (m_impl->activeRemoteDrag.has_value())
            {
                m_impl->activeRemoteDrag.reset();
                m_impl->NotifyRemoteDragVisual(false, ClipboardSync::DragFileIconKind::Generic, 0);
            }
        }
        m_impl->SyncPasteHotkey();
        m_impl->NotifyUi();
    }

    void Manager::AuthorizeDragToken(
        std::string const& token,
        std::string const& dragId,
        std::vector<std::filesystem::path> const& paths)
    {
        if (!m_impl || m_impl->stopping.load(std::memory_order_acquire)) return;
        uint64_t now = NowSteadyMs();
        {
            std::lock_guard<std::mutex> lock(m_impl->tokenMutex);
            m_impl->dragFileToken.Authorize(token, dragId, paths, now, kDragFileTokenTtlMs);
            m_impl->fileTokenTable.Authorize(
                token, paths, now, FileTokenKind::Drag, dragId, ClipboardSync::kFileTokenTtlMs);
        }
        MiDisplay::AppLogger::Shared().Info(
            "[DRAG-TOKEN] authorize dragId=" + dragId + " items=" + std::to_string(paths.size()),
            MiDisplay::LogCategory::App);
    }

    void Manager::RevokeDragToken(std::string const& dragId)
    {
        if (!m_impl) return;
        {
            std::lock_guard<std::mutex> lock(m_impl->tokenMutex);
            m_impl->dragFileToken.Revoke(dragId);
            m_impl->fileTokenTable.RevokeDrag(dragId);
        }
        MiDisplay::AppLogger::Shared().Info(
            "[DRAG-TOKEN] revoke dragId=" + (dragId.empty() ? std::string("*") : dragId),
            MiDisplay::LogCategory::App);
    }

    void Manager::ClearRemoteDragSession()
    {
        if (!m_impl) return;
        if (m_impl->activeRemoteDrag.has_value())
        {
            m_impl->activeRemoteDrag.reset();
            m_impl->NotifyRemoteDragVisual(false, ClipboardSync::DragFileIconKind::Generic, 0);
        }
    }

    void Manager::TriggerReverseDragDropReceive(
        ClipboardSync::DragSessionSyncPayload const& drag,
        int dropX,
        int dropY)
    {
        if (!m_impl || m_impl->stopping.load(std::memory_order_acquire)) return;
        POINT pt{ dropX, dropY };
        auto dropTarget = m_impl->DetectDropTargetAtPoint(pt);
        MiDisplay::AppLogger::Shared().Info(
            "[DRAG-REV] ctrl_commit_drop dragId=" + drag.dragId
            + " pt=(" + std::to_string(dropX) + "," + std::to_string(dropY) + ")"
            + " kind=" + std::to_string(static_cast<int>(dropTarget.kind))
            + " dest=" + Util::WideToUtf8(dropTarget.destDir),
            MiDisplay::LogCategory::App);
        m_impl->TriggerDragDropReceive(drag, dropTarget);
    }

    uint64_t Manager::ClipboardEnabledEpoch() const noexcept
    {
        return m_impl->enabledEpoch.load(std::memory_order_acquire);
    }

    uint64_t Manager::ClockWatermark() const { return m_impl->stateMachine.ClockWatermark(); }
    void Manager::ObserveClock(uint64_t clock) { m_impl->stateMachine.ObserveClock(clock); }

    void Manager::HandleClipboardClockHello(uint64_t clock, uint64_t reply)
    {
        if (!m_impl->controlConnected || !m_impl->IsCurrentSession(m_impl->controlSession)
            || !m_impl->stateMachine.ObserveClock(clock) || !m_impl->clockHandshake.AcceptReply(reply)) return;
        m_impl->clockDeadlineMs = 0;
        // 初始序号为 0 时无法确认内容是否变化，必须收到实际的 WM_CLIPBOARDUPDATE。
        if (m_impl->clipboardSequence || m_impl->notifiedWhileWaiting) HandleClipboardUpdate();
        m_impl->UpdateTimerNeed();
    }

    void Manager::HandleClipboardUpdate()
    {
        DWORD const current = GetClipboardSequenceNumber();
        if (!m_impl->IsNewClipboardSequence(current)
            || (current == m_impl->waitingBulkSequence && !m_impl->bulkConnected)) return;

        // 本机发生真实复制行为：仅清空「待粘贴剪贴板索引提示」，绝不销毁 16 槽多 Token 表中的拖拽或近期文件拉取 Token
        bool hadArmed = m_impl->stateMachine.IsRemoteFileIndexArmed();
        if (!m_impl->enabled || !m_impl->controlConnected || !m_impl->clockHandshake.Ready()
            || !m_impl->IsCurrentSession(m_impl->controlSession))
        {
            m_impl->notifiedWhileWaiting = m_impl->enabled && m_impl->controlConnected;
            if (hadArmed)
            {
                m_impl->stateMachine.OnLocalNonSyncCopy();
                m_impl->SyncRustClearRemoteFileIndex();
                m_impl->SyncPasteHotkey();
                m_impl->NotifyUi();
            }
            return;
        }

        if (!OpenClipboardWithRetry(m_impl->listenerHwnd))
        {
            // 首次复制时源应用可能尚未释放剪贴板。只补试一次，重读时仍逐项执行隐私检查。
            if (!m_impl->retryClipboardAtMs)
            {
                m_impl->retryClipboardAtMs = NowSteadyMs() + 150;
                m_impl->UpdateTimerNeed();
            }
            return;
        }

        // 等待 OpenClipboard 时可能已经发生下一次复制。以加锁后的最新序号为准，并去重迟到的 WM_CLIPBOARDUPDATE。
        DWORD const seq = GetClipboardSequenceNumber();
        if (!m_impl->IsNewClipboardSequence(seq))
        {
            CloseClipboard();
            return;
        }
        m_impl->clipboardSequence = seq;
        m_impl->retryClipboardAtMs = 0;
        m_impl->waitingBulkSequence = 0;
        auto const& fmts = ClipboardFormats::Get();

        // 隐私过滤：1Password / Bitwarden / Windows 剪贴板历史排除标记绝不同步
        if (fmts.excludeMonitor != 0 && IsClipboardFormatAvailable(fmts.excludeMonitor) != FALSE)
        {
            CloseClipboard();
            m_impl->stateMachine.OnLocalNonSyncCopy();
            m_impl->SyncRustClearRemoteFileIndex();
            m_impl->SyncPasteHotkey();
            if (hadArmed) m_impl->NotifyUi();
            return;
        }
        if (fmts.canIncludeHistory != 0 && IsClipboardFormatAvailable(fmts.canIncludeHistory) != FALSE)
        {
            HANDLE hFlag = GetClipboardData(fmts.canIncludeHistory);
            bool blocked = true;
            if (hFlag && GlobalSize(hFlag) >= sizeof(DWORD))
            {
                if (auto const* pFlag = static_cast<DWORD const*>(GlobalLock(hFlag)))
                {
                    blocked = (*pFlag == 0);
                    GlobalUnlock(hFlag);
                }
            }
            if (blocked)
            {
                CloseClipboard();
                m_impl->stateMachine.OnLocalNonSyncCopy();
                m_impl->SyncRustClearRemoteFileIndex();
                m_impl->SyncPasteHotkey();
                if (hadArmed) m_impl->NotifyUi();
                return;
            }
        }

        // 分类 1：CF_HDROP（1..N 个任意大小文件/文件夹，仅顶层 stat，<0.2ms 广播 0x24 索引并登记 16 槽多 Token 表）
        if (IsClipboardFormatAvailable(CF_HDROP) != FALSE)
        {
            std::vector<std::filesystem::path> paths;
            if (HDROP hDrop = static_cast<HDROP>(GetClipboardData(CF_HDROP)))
            {
                UINT count = DragQueryFileW(hDrop, 0xFFFFFFFFu, nullptr, 0);
                paths.reserve(count);
                for (UINT i = 0; i < count; ++i)
                {
                    UINT len = DragQueryFileW(hDrop, i, nullptr, 0);
                    if (len == 0) continue;
                    std::wstring buf(len + 1, L'\0');
                    if (DragQueryFileW(hDrop, i, buf.data(), len + 1) > 0)
                    {
                        buf.resize(len);
                        paths.emplace_back(buf);
                    }
                }
            }
            CloseClipboard();

            if (paths.empty())
            {
                m_impl->stateMachine.OnLocalNonSyncCopy();
                m_impl->SyncRustClearRemoteFileIndex();
                m_impl->SyncPasteHotkey();
                if (hadArmed) m_impl->NotifyUi();
                return;
            }

            if (!m_impl->IsCurrentSession(m_impl->controlSession)) return;
            std::string token = ClipboardSync::GenerateCapabilityToken();
            uint64_t clock = m_impl->stateMachine.OnLocalCopyFiles(token, paths);
            if (!clock) return;
            m_impl->CancelBlobSend();
            if (hadArmed) m_impl->SyncRustClearRemoteFileIndex();
            {
                std::lock_guard<std::mutex> lock(m_impl->tokenMutex);
                m_impl->fileTokenTable.Authorize(
                    token, paths, NowSteadyMs(), FileTokenKind::Clipboard, {}, ClipboardSync::kFileTokenTtlMs);
            }
            m_impl->SyncPasteHotkey();

            auto idx = ClipboardSync::BuildRemoteFileIndex(paths, clock, m_impl->stateMachine.LocalHostId(), token);
            if (m_impl->callbacks.sendControlJson)
            {
                bool const sent = m_impl->callbacks.sendControlJson(
                    PeerProtocol::PeerMessageType::RemoteFileIndex,
                    ClipboardSync::SerializeRemoteFileIndex(idx),
                    0);
                if (sent) m_impl->RecordFiles(idx, &paths);
            }
            if (hadArmed) m_impl->NotifyUi();
            return;
        }

        // 分类 2：图片（优先原生 "PNG"，否则经 GDI+ 无损编码 CF_DIBV5 / CF_DIB / CF_BITMAP）
        bool hasPng = (fmts.png != 0 && IsClipboardFormatAvailable(fmts.png) != FALSE);
        bool hasDibV5 = (IsClipboardFormatAvailable(CF_DIBV5) != FALSE);
        bool hasDib = (IsClipboardFormatAvailable(CF_DIB) != FALSE);
        bool hasBitmap = (IsClipboardFormatAvailable(CF_BITMAP) != FALSE);
        if (hasPng || hasDibV5 || hasDib || hasBitmap)
        {
            if (!m_impl->bulkConnected)
            {
                CloseClipboard();
                m_impl->WaitForClipboardBulk(seq);
                return;
            }
            std::optional<std::vector<uint8_t>> pngBytes;
            if (hasPng)
            {
                if (HANDLE hPng = GetClipboardData(fmts.png))
                {
                    SIZE_T sz = GlobalSize(hPng);
                    if (sz > 0 && sz <= ClipboardSync::kMaxClipboardBlobBytes)
                    {
                        if (void const* p = GlobalLock(hPng))
                        {
                            pngBytes.emplace(static_cast<uint8_t const*>(p), static_cast<uint8_t const*>(p) + sz);
                            GlobalUnlock(hPng);
                        }
                    }
                }
            }
            if (!pngBytes && (hasDibV5 || hasDib))
            {
                UINT fmt = hasDibV5 ? CF_DIBV5 : CF_DIB;
                if (HANDLE hDib = GetClipboardData(fmt))
                {
                    SIZE_T sz = GlobalSize(hDib);
                    if (sz >= sizeof(BITMAPINFOHEADER))
                    {
                        if (auto const* p = static_cast<uint8_t const*>(GlobalLock(hDib)))
                        {
                            pngBytes = EncodeDibMemoryToPng(p, sz);
                            GlobalUnlock(hDib);
                        }
                    }
                }
            }
            if (!pngBytes && hasBitmap && EnsureGdiplusStarted())
            {
                if (HBITMAP hBmp = static_cast<HBITMAP>(GetClipboardData(CF_BITMAP)))
                {
                    std::unique_ptr<Gdiplus::Bitmap> bmp(Gdiplus::Bitmap::FromHBITMAP(hBmp, nullptr));
                    pngBytes = EncodeGdiplusBitmapToPng(bmp.get());
                }
            }
            CloseClipboard();

            if (pngBytes && !pngBytes->empty())
            {
                if (!m_impl->IsCurrentSession(m_impl->controlSession)) return;
                uint64_t clock = m_impl->stateMachine.OnLocalCopyBlob();
                if (!clock) return;
                m_impl->CancelBlobSend();
                if (hadArmed) m_impl->SyncRustClearRemoteFileIndex();
                m_impl->SyncPasteHotkey();
                m_impl->StartBlobSendAsync(clock, "image/png", std::move(*pngBytes));
                if (hadArmed) m_impl->NotifyUi();
            }
            return;
        }

        // 分类 3：纯文本（CF_UNICODETEXT -> UTF-8，<=768KB 走 Control 0x20，更大走 Bulk 0x21..0x23）
        if (IsClipboardFormatAvailable(CF_UNICODETEXT) != FALSE)
        {
            std::wstring wide;
            if (HANDLE hText = GetClipboardData(CF_UNICODETEXT))
            {
                SIZE_T bytes = GlobalSize(hText);
                if (bytes >= sizeof(wchar_t))
                {
                    if (auto const* ptr = static_cast<wchar_t const*>(GlobalLock(hText)))
                    {
                        size_t maxChars = bytes / sizeof(wchar_t);
                        size_t len = wcsnlen(ptr, maxChars);
                        wide.assign(ptr, len);
                        GlobalUnlock(hText);
                    }
                }
            }
            CloseClipboard();

            std::string utf8 = Util::WideToUtf8(wide);
            if (utf8.empty())
            {
                if (hadArmed)
                {
                    m_impl->stateMachine.OnLocalNonSyncCopy();
                    m_impl->SyncRustClearRemoteFileIndex();
                    m_impl->SyncPasteHotkey();
                    m_impl->NotifyUi();
                }
                return;
            }

            if (!m_impl->IsCurrentSession(m_impl->controlSession)) return;
            if (utf8.size() > ClipboardSync::kInlineTextLimitBytes && !m_impl->bulkConnected)
            {
                m_impl->WaitForClipboardBulk(seq);
                return;
            }
            uint64_t clock = m_impl->stateMachine.OnLocalCopyText();
            if (!clock) return;
            m_impl->CancelBlobSend();
            if (hadArmed) m_impl->SyncRustClearRemoteFileIndex();
            m_impl->SyncPasteHotkey();

            if (utf8.size() <= ClipboardSync::kInlineTextLimitBytes)
            {
                ClipboardSync::ClipboardTextPayload pkt{ clock, m_impl->stateMachine.LocalHostId(), std::move(utf8) };
                if (m_impl->callbacks.sendControlJson)
                {
                    bool const sent = m_impl->callbacks.sendControlJson(
                        PeerProtocol::PeerMessageType::ClipboardText,
                        ClipboardSync::SerializeClipboardText(pkt),
                        0);
                    if (sent && m_impl->historyStore->RecordText(pkt.text, {}, {}, NowEpochSec(), true))
                        m_impl->NotifyHistoryChanged();
                    MiDisplay::AppLogger::Shared().Debug(sent ? "[Clipboard] text queued" : "[Clipboard] text send failed");
                }
            }
            else
            {
                std::vector<uint8_t> raw(utf8.begin(), utf8.end());
                m_impl->StartBlobSendAsync(clock, "text/plain", std::move(raw));
            }
            if (hadArmed) m_impl->NotifyUi();
            return;
        }

        CloseClipboard();
        m_impl->stateMachine.OnLocalNonSyncCopy();
        m_impl->SyncRustClearRemoteFileIndex();
        m_impl->SyncPasteHotkey();
        if (hadArmed) m_impl->NotifyUi();
    }

    bool Manager::HandleHotkey(int hotkeyId)
    {
        if (hotkeyId != kPasteHotkeyId) return false;
        m_impl->TriggerPaste(/*forceDefaultDir=*/false);
        return true;
    }

    void Manager::Tick()
    {
        uint64_t nowMs = NowSteadyMs();
        if (m_impl->clockDeadlineMs && nowMs >= m_impl->clockDeadlineMs)
        {
            m_impl->clockDeadlineMs = 0;
            if (m_impl->clockHandshake.AllowLegacy() && (m_impl->clipboardSequence || m_impl->notifiedWhileWaiting))
                HandleClipboardUpdate();
        }
        if (m_impl->retryClipboardAtMs && nowMs >= m_impl->retryClipboardAtMs)
        {
            if (!m_impl->waitingBulkSequence || m_impl->bulkConnected) HandleClipboardUpdate();
            if (m_impl->retryClipboardAtMs <= nowMs)
            {
                m_impl->waitingBulkSequence = 0;
                m_impl->retryClipboardAtMs = 0;
            }
        }
        m_impl->ReapFinishedWorkers();

        // 聊天应用 <250ms 直贴回放短暂挂起热键结束 -> 恢复动态注册
        if (m_impl->hotkeySuspendUntilMs > 0 && nowMs >= m_impl->hotkeySuspendUntilMs)
        {
            m_impl->hotkeySuspendUntilMs = 0;
            m_impl->SyncPasteHotkey();
        }

        MultiTransferTracker::TickOutcome outcome{};
        {
            std::lock_guard<std::mutex> lock(m_impl->trackerMutex);
            outcome = m_impl->multiTracker.Tick(nowMs);
        }

        // W2: 8s Manifest 超时 -> 清理对应 ReceiveSession 并发 0x2A cancel
        for (auto const& tid : outcome.manifestTimeoutReceives)
        {
            std::shared_ptr<Impl::ReceiveSession> sess;
            {
                std::lock_guard<std::mutex> lock(m_impl->recvMutex);
                auto it = m_impl->receiveSessionsByTransfer.find(tid);
                if (it != m_impl->receiveSessionsByTransfer.end())
                {
                    sess = it->second;
                    m_impl->receiveSessionsByStream.erase(sess->streamId);
                    m_impl->receiveSessionsByTransfer.erase(it);
                    m_impl->retiringReceiveSessions.push_back(sess);
                }
            }
            m_impl->SignalReceiveAborted(sess, "manifest_timeout");
            m_impl->SyncRustCancelTransfer(tid);
            m_impl->SendTransferControl(tid, "cancel", "manifest_timeout", 0, 0);
        }

        // W1: Active 接收 20s 停滞超时（Paused 已豁免）-> 清理对应 ReceiveSession 并发 0x2A cancel
        for (auto const& tid : outcome.stallTimeoutReceives)
        {
            std::shared_ptr<Impl::ReceiveSession> sess;
            {
                std::lock_guard<std::mutex> lock(m_impl->recvMutex);
                auto it = m_impl->receiveSessionsByTransfer.find(tid);
                if (it != m_impl->receiveSessionsByTransfer.end())
                {
                    sess = it->second;
                    m_impl->receiveSessionsByStream.erase(sess->streamId);
                    m_impl->receiveSessionsByTransfer.erase(it);
                    m_impl->retiringReceiveSessions.push_back(sess);
                }
            }
            m_impl->SignalReceiveAborted(sess, "receive_timeout");
            m_impl->SyncRustCancelTransfer(tid);
            m_impl->SendTransferControl(tid, "cancel", "receive_timeout", 0, 0);
        }

        // 发送端 15s complete_ack 保底超时 -> 从 sendSessions 摘除
        for (auto const& tid : outcome.ackTimeoutSends)
        {
            m_impl->SyncRustRemoveTransfer(tid);
            m_impl->RetireSendSession(tid);
        }

        if (outcome.changed)
        {
            m_impl->NotifyUi();
        }
        else
        {
            m_impl->UpdateTimerNeed();
        }
    }

    void Manager::HandleControlMessage(
        PeerProtocol::PeerMessageType msgType,
        uint16_t /*streamId*/,
        std::vector<uint8_t> const& payload)
    {
        std::string_view json(reinterpret_cast<char const*>(payload.data()), payload.size());

        if ((msgType == PeerProtocol::PeerMessageType::ClipboardText
             || msgType == PeerProtocol::PeerMessageType::RemoteFileIndex)
            && !m_impl->CanApplyRemoteClipboard())
        {
            if (m_impl->controlConnected && m_impl->IsCurrentSession(m_impl->controlSession))
            {
                if (auto clock = ClipboardSync::ParseClipboardClock(json)) ObserveClock(*clock);
            }
            return;
        }

        switch (msgType)
        {
        case PeerProtocol::PeerMessageType::ClipboardText:
        {
            auto pkt = ClipboardSync::ParseClipboardText(json);
            if (!pkt) return;
            if (m_impl->stateMachine.OnRemoteText(*pkt))
            {
                m_impl->CancelBlobSend();
                m_impl->SyncPasteHotkey();
                if (m_impl->WriteUnicodeTextToClipboard(Util::Utf8ToWide(pkt->text)))
                {
                    auto const id = pkt->text.size() > kMaxClipboardHistoryPayloadBytes
                        ? m_impl->historyStore->RecordLargePreview("text/plain", pkt->text, pkt->originHostId, NowEpochSec())
                        : m_impl->historyStore->RecordText(pkt->text, pkt->originHostId, {}, NowEpochSec());
                    if (id) m_impl->NotifyHistoryChanged();
                }
                m_impl->NotifyUi();
            }
            else
            {
                MiDisplay::AppLogger::Shared().Debug("[Clipboard] stale text ignored");
            }
            break;
        }
        case PeerProtocol::PeerMessageType::RemoteFileIndex:
        {
            auto pkt = ClipboardSync::ParseRemoteFileIndex(json);
            if (!pkt) return;
            if (m_impl->stateMachine.OnRemoteFileIndex(*pkt))
            {
                m_impl->CancelBlobSend();
                if (pkt->cleared)
                {
                    m_impl->SyncRustClearRemoteFileIndex();
                }
                else
                {
                    m_impl->SyncRustArmRemoteFileIndex(*pkt);
                    m_impl->RecordFiles(*pkt);
                }
                m_impl->SyncPasteHotkey();
                m_impl->NotifyUi();
            }
            break;
        }
        case PeerProtocol::PeerMessageType::FilePullRequest:
        {
            auto reqOpt = ClipboardSync::ParseFilePullRequest(json);
            if (!reqOpt) return;
            auto const& req = *reqOpt;
            uint64_t nowMs = NowSteadyMs();

            // 16 槽多 Token TTL 表 + 常规剪贴板槽 + 拖拽槽联合校验（快照源路径列表）
            auto pathsOpt = m_impl->ValidatePullTokenAny(req.token, nowMs);
            if (!m_impl->bulkConnected)
            {
                // W2: Bulk 未连接时改由 Control 信道回发 0x2A cancel(bulk_disconnected)，绝不让对端干等 8s
                MiDisplay::AppLogger::Shared().Warn(
                    "[XFER #" + req.transferId + "] fail dir=tx reason=bulk_disconnected",
                    MiDisplay::LogCategory::Peer);
                m_impl->SendTransferControl(req.transferId, "cancel", "bulk_disconnected", 0, 0);
                return;
            }
            if (!pathsOpt || pathsOpt->empty())
            {
                MiDisplay::AppLogger::Shared().Warn(
                    "[XFER #" + req.transferId + "] fail dir=tx reason=invalid_or_expired_token",
                    MiDisplay::LogCategory::Peer);
                m_impl->SendTransferControl(req.transferId, "cancel", "invalid_or_expired_token", 0, 0);
                return;
            }

            // W6: 严禁在 UI/托盘线程同步 join 任何已有发送线程，严禁杀掉已有并发发送
            auto paths = std::move(*pathsOpt);
            auto idx = ClipboardSync::BuildRemoteFileIndex(
                paths, m_impl->stateMachine.CurrentClock(), m_impl->stateMachine.LocalHostId(), req.token);
            std::wstring headlineW = FormatIndexHeadline(idx);

            uint32_t slotId = 0;
            {
                std::lock_guard<std::mutex> lock(m_impl->trackerMutex);
                if (m_impl->multiTracker.CanStartSend())
                {
                    slotId = m_impl->multiTracker.Begin(
                        req.transferId,
                        ClipboardSync::TransferDirection::Sending,
                        Util::WideToUtf8(headlineW),
                        ClipboardSync::PasteTargetKind::OtherApp,
                        "",
                        nowMs,
                        idx.itemCount,
                        idx.knownBytes,
                        !idx.hasDirectories,
                        /*isDragDrop=*/false);
                }
            }
            if (slotId == 0)
            {
                MiDisplay::AppLogger::Shared().Warn(
                    "[XFER #" + req.transferId + "] fail dir=tx reason=too_many_transfers",
                    MiDisplay::LogCategory::Peer);
                m_impl->SendTransferControl(req.transferId, "cancel", "too_many_transfers", 0, 0);
                return;
            }

            auto session = std::make_shared<Impl::SendSession>();
            session->transferId = req.transferId;
            session->streamId = req.streamId;
            session->slotId = slotId;
            session->sourcePaths = std::move(paths);
            session->targetOs = req.targetOs;
            session->rustChunks = req.fileChunkVersion == 3
                && NegotiatePeerTransferProtocol(kCapFilePullStream) == NegotiatedTransferProtocol::V3RustBlake3Lz4;
            session->startedAtTick = nowMs;
            m_impl->SyncRustUpsertTransfer(
                req.transferId,
                idx.itemCount > 0 ? static_cast<uint32_t>(idx.itemCount) : 1u,
                0u,
                idx.knownBytes);

            MiDisplay::AppLogger::Shared().Info(
                "[XFER #" + req.transferId + "] start dir=tx items=" + std::to_string(idx.itemCount)
                + " bytes=" + std::to_string(idx.knownBytes)
                + " has_dirs=" + std::string(idx.hasDirectories ? "1" : "0")
                + " target=" + req.targetOs,
                MiDisplay::LogCategory::Peer);

            {
                std::lock_guard<std::mutex> lock(m_impl->sendMutex);
                m_impl->sendSessions[req.transferId] = session;
            }
            m_impl->NotifyUi();

            session->worker = std::thread([this, session]() {
                uint64_t lastUiNotifyMs = 0;
                uint64_t lastThroughputLogMs = session->startedAtTick;

                auto emitWithResumeDrain = [this, session](PeerProtocol::PeerMessageType type, std::vector<uint8_t> const& data) -> bool {
                    // 先把上次暂停时从 BulkFrameScheduler Purge 出来的未发帧按原 FIFO 顺序无损补发
                    for (;;)
                    {
                        if (session->cancelled.load(std::memory_order_acquire)
                            || m_impl->stopping.load(std::memory_order_acquire))
                        {
                            return false;
                        }
                        std::optional<ClipboardSync::BulkFrame> pendingFrame;
                        {
                            std::lock_guard<std::mutex> cl(session->ctrlMutex);
                            if (!session->pendingOnResume.empty())
                            {
                                pendingFrame = std::move(session->pendingOnResume.front());
                                session->pendingOnResume.pop_front();
                            }
                        }
                        if (!pendingFrame.has_value()) break;

                        if (!m_impl->EmitBulkRaw(
                                pendingFrame->msgType,
                                pendingFrame->payload.data(),
                                pendingFrame->payload.size(),
                                session->streamId,
                                pendingFrame->priority))
                        {
                            if (session->paused.load(std::memory_order_acquire)
                                && !session->cancelled.load(std::memory_order_acquire))
                            {
                                std::lock_guard<std::mutex> cl(session->ctrlMutex);
                                session->pendingOnResume.push_front(std::move(*pendingFrame));
                            }
                            return false;
                        }
                    }

                    // Arm before enqueue so a fast ACK cannot outrun the tray callback.
                    if (type == PeerProtocol::PeerMessageType::FileStreamEnd)
                    {
                        auto end = ClipboardSync::ParseFileStreamEnd(
                            std::string_view(reinterpret_cast<char const*>(data.data()), data.size()));
                        if (!end) return false;
                        if (end->scope == "transfer" && end->ok)
                        {
                            std::lock_guard<std::mutex> lock(m_impl->trackerMutex);
                            if (!m_impl->multiTracker.MarkSendStreamEndSent(
                                session->transferId, NowSteadyMs(), end->totalBytes, end->totalFiles)) return false;
                        }
                    }
                    // Purged frames above are already encoded. Only transform new frames.
                    auto const* wire = &data;
                    std::vector<uint8_t> encoded;
                    if (session->rustChunks && type == PeerProtocol::PeerMessageType::FileStreamManifest)
                    {
                        auto mf = ClipboardSync::ParseFileStreamManifest(
                            std::string_view(reinterpret_cast<char const*>(data.data()), data.size()));
                        if (!mf) return false;
                        mf->fileChunkVersion = 3;
                        auto json = ClipboardSync::SerializeFileStreamManifest(*mf);
                        encoded.assign(json.begin(), json.end());
                        wire = &encoded;
                    }
                    else if (session->rustChunks && type == PeerProtocol::PeerMessageType::FileChunkData)
                    {
                        if (!TransformRustFileChunk(data, false, encoded)) return false;
                        wire = &encoded;
                    }
                    return m_impl->EmitBulkRaw(
                        type,
                        wire->data(),
                        wire->size(),
                        session->streamId,
                        ClipboardSync::BulkPriority::Auto);
                };

                ClipboardSync::StreamFilesOptions opts{};
                opts.cancelFlag = &session->cancelled;
                opts.cancelCheck = [this, session]() {
                    return session->cancelled.load(std::memory_order_acquire)
                        || m_impl->stopping.load(std::memory_order_acquire);
                };
                opts.pauseCheck = [session]() {
                    return session->paused.load(std::memory_order_acquire);
                };
                opts.waitWhilePaused = [this, session]() -> bool {
                    std::unique_lock<std::mutex> ul(session->ctrlMutex);
                    session->ctrlCv.wait(ul, [&]() {
                        return !session->paused.load(std::memory_order_acquire)
                            || session->cancelled.load(std::memory_order_acquire)
                            || m_impl->stopping.load(std::memory_order_acquire);
                    });
                    return !session->cancelled.load(std::memory_order_acquire)
                        && !m_impl->stopping.load(std::memory_order_acquire);
                };
                opts.chunkSizeProvider = [this]() -> size_t {
                    if (m_impl->callbacks.shouldUseSmallBulkChunks)
                    {
                        return m_impl->callbacks.shouldUseSmallBulkChunks()
                            ? ClipboardSync::kSmallChunkSizeBytes
                            : ClipboardSync::kChunkSizeBytes;
                    }
                    std::lock_guard<std::mutex> lock(m_impl->trackerMutex);
                    return (m_impl->multiTracker.ActiveSendCount() > 1u)
                        ? ClipboardSync::kSmallChunkSizeBytes
                        : ClipboardSync::kChunkSizeBytes;
                };
                opts.onProgress = [this, session, &lastUiNotifyMs, &lastThroughputLogMs, transferId = session->transferId](
                    uint64_t bytesSent, uint64_t totalBytes, int filesSent, int totalFiles, bool manifestFinal) {
                    uint64_t now = NowSteadyMs();
                    if (now >= lastThroughputLogMs && (now - lastThroughputLogMs) >= 5000ull)
                    {
                        lastThroughputLogMs = now;
                        uint64_t elapsedMs = (now >= session->startedAtTick) ? (now - session->startedAtTick) : 1;
                        MiDisplay::AppLogger::Shared().Info(
                            "[XFER #" + transferId + "] progress dir=tx done=" + std::to_string(bytesSent)
                            + "/" + std::to_string(totalBytes)
                            + " files=" + std::to_string(filesSent) + "/" + std::to_string(totalFiles)
                            + " rate=" + ClipboardSync::FormatTransferMbps(bytesSent, elapsedMs) + "MB/s",
                            MiDisplay::LogCategory::Peer);
                    }
                    if (now - lastUiNotifyMs < 150 && bytesSent < totalBytes) return;
                    lastUiNotifyMs = now;
                    m_impl->PostToTray([this, transferId, now, bytesSent, totalBytes, filesSent, totalFiles, manifestFinal]() {
                        bool updated = false;
                        {
                            std::lock_guard<std::mutex> lock(m_impl->trackerMutex);
                            updated = m_impl->multiTracker.Update(
                                transferId, now, bytesSent, totalBytes, filesSent, totalFiles, manifestFinal);
                        }
                        if (updated)
                        {
                            m_impl->SyncRustUpsertTransfer(
                                transferId,
                                totalFiles > 0 ? static_cast<uint32_t>(totalFiles) : 1u,
                                bytesSent,
                                totalBytes);
                            m_impl->NotifyUi();
                        }
                    });
                };

                auto res = ClipboardSync::StreamFilesToPeer(
                    session->transferId,
                    session->sourcePaths,
                    session->targetOs,
                    emitWithResumeDrain,
                    opts);

                {
                    std::lock_guard<std::mutex> cl(session->ctrlMutex);
                    session->dirsSent = res.dirsSent;
                    session->topExts = res.topExts;
                }
                if (!res.ok && !res.cancelled)
                {
                    uint64_t failNow = NowSteadyMs();
                    uint64_t elapsedMs = (failNow >= session->startedAtTick) ? (failNow - session->startedAtTick) : 0;
                    MiDisplay::AppLogger::Shared().Warn(
                        "[XFER #" + session->transferId + "] fail dir=tx reason="
                        + (res.error.empty() ? "send_failed" : res.error)
                        + " done=" + std::to_string(res.bytesSent)
                        + " files=" + std::to_string(res.filesSent)
                        + " elapsed_ms=" + std::to_string(elapsedMs),
                        MiDisplay::LogCategory::Peer);
                }

                if (m_impl->callbacks.removeBulkStream)
                {
                    m_impl->callbacks.removeBulkStream(session->streamId);
                }

                // W2: 若 Manifest 发送失败，改由 Control 回发 0x2A cancel(bulk_disconnected) 避免对端干等 8s
                if (!res.ok && !res.cancelled && res.error == "emit_manifest_failed")
                {
                    m_impl->SendTransferControl(session->transferId, "cancel", "bulk_disconnected", 0, 0);
                }

                std::string tid = session->transferId;
                m_impl->PostToTray([this, tid, res]() {
                    uint64_t now = NowSteadyMs();
                    bool updated = false;
                    {
                        std::lock_guard<std::mutex> lock(m_impl->trackerMutex);
                        // W5: 仅当目标会话仍为未终结且不在墓碑表中才更新
                        if (m_impl->multiTracker.IsOngoing(tid) && !m_impl->multiTracker.IsTombstoned(tid, now))
                        {
                            if (res.ok)
                            {
                                updated = m_impl->multiTracker.MarkSendStreamEndSent(tid, now, res.bytesSent, res.filesSent);
                            }
                            else if (res.cancelled)
                            {
                                updated = m_impl->multiTracker.MarkCancelled(tid, now);
                            }
                            else
                            {
                                updated = m_impl->multiTracker.MarkFailed(tid, now, res.error.empty() ? "发送失败" : res.error);
                            }
                        }
                    }
                    if (!res.ok)
                    {
                        m_impl->SyncRustRemoveTransfer(tid);
                        m_impl->RetireSendSession(tid);
                    }
                    if (updated) m_impl->NotifyUi();
                });

                session->finished.store(true, std::memory_order_release);
            });
            break;
        }
        case PeerProtocol::PeerMessageType::FileTransferControl:
        {
            auto ctrlOpt = ClipboardSync::ParseFileTransferControl(json);
            if (!ctrlOpt) return;
            auto const& ctrl = *ctrlOpt;

            if (ctrl.action == "cancel")
            {
                // W3: 严格按 transferId 匹配且仅影响未终结会话，绝不误伤其他并发或新建传输
                (void)m_impl->ApplyCancel(ctrl.transferId, ctrl.reason, /*notifyPeer=*/false);
            }
            else if (ctrl.action == "pause")
            {
                (void)m_impl->ApplyPause(ctrl.transferId, ctrl.reason, /*notifyPeer=*/false);
            }
            else if (ctrl.action == "resume")
            {
                (void)m_impl->ApplyResume(ctrl.transferId, ctrl.reason, /*notifyPeer=*/false);
            }
            else if (ctrl.action == "progress")
            {
                uint64_t now = NowSteadyMs();
                bool updated = false;
                uint32_t ctrlItemCount = 1u;
                uint64_t ctrlMergedBytes = 0u;
                uint64_t ctrlMergedTotal = 0u;
                {
                    std::lock_guard<std::mutex> lock(m_impl->trackerMutex);
                    auto snapOpt = m_impl->multiTracker.FindSnapshot(ctrl.transferId);
                    if (snapOpt
                        && snapOpt->direction == ClipboardSync::TransferDirection::Sending
                        && snapOpt->phase == ClipboardSync::TransferPhase::Running)
                    {
                        uint64_t mergedBytes = (std::max)(snapOpt->bytesDone, ctrl.bytesDone);
                        uint64_t mergedTotal = ctrl.totalBytes > 0 ? ctrl.totalBytes : snapOpt->totalBytes;
                        ctrlItemCount = snapOpt->totalFiles > 0 ? static_cast<uint32_t>(snapOpt->totalFiles) : 1u;
                        ctrlMergedBytes = mergedBytes;
                        ctrlMergedTotal = mergedTotal;
                        updated = m_impl->multiTracker.Update(
                            ctrl.transferId,
                            now,
                            mergedBytes,
                            mergedTotal,
                            snapOpt->filesDone,
                            snapOpt->totalFiles,
                            snapOpt->manifestFinal);
                    }
                }
                if (updated)
                {
                    m_impl->SyncRustUpsertTransfer(
                        ctrl.transferId,
                        ctrlItemCount,
                        ctrlMergedBytes,
                        ctrlMergedTotal);
                    m_impl->NotifyUi();
                }
            }
            else if (ctrl.action == "complete_ack")
            {
                uint64_t now = NowSteadyMs();
                bool completed = false;
                {
                    std::lock_guard<std::mutex> lock(m_impl->trackerMutex);
                    auto snapOpt = m_impl->multiTracker.FindSnapshot(ctrl.transferId);
                    if (snapOpt && m_impl->multiTracker.AcceptsAck(ctrl.transferId, ctrl.bytesDone, ctrl.totalBytes))
                    {
                        completed = m_impl->multiTracker.MarkCompleted(ctrl.transferId, now);
                    }
                }
                if (completed)
                {
                    uint64_t startedAt = now;
                    int dirsSent = 0;
                    std::string topExts = "none";
                    uint64_t doneBytes = ctrl.totalBytes > 0 ? ctrl.totalBytes : ctrl.bytesDone;
                    int totalFiles = 0;
                    {
                        std::lock_guard<std::mutex> lock(m_impl->sendMutex);
                        auto it = m_impl->sendSessions.find(ctrl.transferId);
                        if (it != m_impl->sendSessions.end() && it->second)
                        {
                            startedAt = it->second->startedAtTick;
                            std::lock_guard<std::mutex> cl(it->second->ctrlMutex);
                            dirsSent = it->second->dirsSent;
                            topExts = it->second->topExts;
                        }
                    }
                    {
                        std::lock_guard<std::mutex> lock(m_impl->trackerMutex);
                        if (auto snapAfter = m_impl->multiTracker.FindSnapshot(ctrl.transferId))
                        {
                            doneBytes = (std::max)(doneBytes, snapAfter->bytesDone);
                            totalFiles = snapAfter->totalFiles;
                        }
                    }
                    uint64_t elapsedMs = (now >= startedAt) ? (now - startedAt) : 0;
                    MiDisplay::AppLogger::Shared().Info(
                        "[XFER #" + ctrl.transferId + "] complete dir=tx files=" + std::to_string(totalFiles)
                        + " dirs=" + std::to_string(dirsSent)
                        + " bytes=" + std::to_string(doneBytes)
                        + " elapsed_ms=" + std::to_string(elapsedMs)
                        + " avg=" + ClipboardSync::FormatTransferMbps(doneBytes, elapsedMs) + "MB/s"
                        + " renames=0 exts=" + topExts,
                        MiDisplay::LogCategory::Peer);
                    m_impl->SyncRustRemoveTransfer(ctrl.transferId);
                    m_impl->RetireSendSession(ctrl.transferId);
                    m_impl->NotifyUi();
                }
            }
            break;
        }
        case PeerProtocol::PeerMessageType::DragSessionSync:
        {
            auto pktOpt = ClipboardSync::ParseDragSessionSync(json);
            if (!pktOpt) return;
            auto const& pkt = *pktOpt;
            MiDisplay::AppLogger::Shared().Info(
                "[DRAG-SYNC] clip_recv_0x2B action=" + pkt.action
                + " dragId=" + pkt.dragId
                + " sid=#" + std::to_string(pkt.kvmSessionId)
                + " count=" + std::to_string(pkt.itemCount)
                + " icon=" + ClipboardSync::DragFileIconKindToString(pkt.iconKind),
                MiDisplay::LogCategory::App);
            if (pkt.action == "enter")
            {
                m_impl->activeRemoteDrag = pkt;
                m_impl->NotifyRemoteDragVisual(true, pkt.iconKind, (std::max)(1, pkt.itemCount));
            }
            else if (pkt.action == "cancel")
            {
                if (TakeMatchingInboundDrag(m_impl->activeRemoteDrag, pkt.dragId, pkt.kvmSessionId))
                {
                    m_impl->NotifyRemoteDragVisual(false, ClipboardSync::DragFileIconKind::Generic, 0);
                }
            }
            break;
        }
        case PeerProtocol::PeerMessageType::DragDropCommit:
        {
            auto commitOpt = ClipboardSync::ParseDragDropCommit(json);
            if (!commitOpt) return;
            auto const& commit = *commitOpt;
            MiDisplay::AppLogger::Shared().Info(
                "[DRAG-SYNC] clip_recv_0x2C dragId=" + commit.dragId
                + " sid=#" + std::to_string(commit.kvmSessionId),
                MiDisplay::LogCategory::App);
            auto drag = TakeMatchingInboundDrag(m_impl->activeRemoteDrag, commit.dragId, commit.kvmSessionId);
            if (!drag)
            {
                MiDisplay::AppLogger::Shared().Warn(
                    "[DRAG-SYNC] clip_recv_0x2C_ignored no_matching_active_drag dragId=" + commit.dragId,
                    MiDisplay::LogCategory::App);
                return;
            }
            m_impl->NotifyRemoteDragVisual(false, ClipboardSync::DragFileIconKind::Generic, 0);

            POINT curPt{};
            if (GetCursorPos(&curPt) == FALSE)
            {
                std::wstring fallback = m_impl->defaultPasteDir.empty()
                    ? DefaultPasteDirectoryPath()
                    : m_impl->defaultPasteDir;
                m_impl->TriggerDragDropReceive(*drag, Impl::DetectedDropTarget{ DropTargetKind::FallbackDefault, fallback });
                break;
            }
            auto dropTarget = m_impl->DetectDropTargetAtPoint(curPt);
            m_impl->TriggerDragDropReceive(*drag, dropTarget);
            break;
        }
        default:
            break;
        }
    }

    void Manager::HandleBulkMessage(
        PeerProtocol::PeerMessageType msgType,
        uint16_t streamId,
        std::vector<uint8_t> const& payload,
        uint64_t bulkSessionGeneration)
    {
        if (m_impl->stopping.load(std::memory_order_acquire)) return;

        // 仅在同一连接与同一次开启期间重组和交付 Blob。关停后只把 Start 的水位传给托盘。
        if (msgType == PeerProtocol::PeerMessageType::ClipboardBlobStart)
        {
            uint64_t const generation = m_impl->blobGeneration.load(std::memory_order_acquire);
            std::string_view json(reinterpret_cast<char const*>(payload.data()), payload.size());
            auto meta = ClipboardSync::ParseClipboardBlobStart(json);
            uint64_t session = 0;
            {
                std::lock_guard<std::mutex> lock(m_impl->blobMutex);
                session = m_impl->blobControlSession;
                if (!bulkSessionGeneration || !m_impl->IsCurrentSession(session, bulkSessionGeneration)
                    || generation != m_impl->blobGeneration.load(std::memory_order_acquire)) return;
                if (!meta || (meta->mime != "text/plain" && meta->mime != "image/png")
                    || meta->totalBytes > ClipboardSync::kMaxClipboardBlobBytes)
                {
                    m_impl->blobReceiver.Reset(streamId);
                    return;
                }
                if (ClipboardEnabledEpoch())
                {
                    m_impl->blobBulkSession = bulkSessionGeneration;
                    m_impl->blobReceiver.Start(streamId, *meta);
                }
            }
            m_impl->PostToTray([this, session, bulkSessionGeneration, clock = meta->clock]() {
                if (session == m_impl->controlSession && m_impl->IsCurrentSession(session, bulkSessionGeneration))
                    ObserveClock(clock);
            });
            return;
        }
        if (msgType == PeerProtocol::PeerMessageType::ClipboardBlobChunk)
        {
            std::lock_guard<std::mutex> lock(m_impl->blobMutex);
            if (ClipboardEnabledEpoch() && m_impl->blobBulkSession == bulkSessionGeneration
                && m_impl->IsCurrentSession(m_impl->blobControlSession, bulkSessionGeneration))
                m_impl->blobReceiver.AppendChunk(streamId, payload.data(), payload.size());
            return;
        }
        if (msgType == PeerProtocol::PeerMessageType::ClipboardBlobEnd)
        {
            std::string_view json(reinterpret_cast<char const*>(payload.data()), payload.size());
            auto end = ClipboardSync::ParseClipboardBlobEnd(json);
            std::optional<ClipboardSync::ClipboardBlobReceiver::CompletedBlob> completed;
            uint64_t generation = 0;
            {
                std::lock_guard<std::mutex> lock(m_impl->blobMutex);
                if (m_impl->blobBulkSession != bulkSessionGeneration) return;
                if (!end || !ClipboardEnabledEpoch() || !m_impl->IsCurrentSession(m_impl->blobControlSession, bulkSessionGeneration))
                {
                    m_impl->blobReceiver.Reset(streamId);
                    return;
                }
                generation = m_impl->blobGeneration.load(std::memory_order_acquire);
                completed = m_impl->blobReceiver.Finish(streamId, *end);
            }
            if (completed)
            {
                auto blob = std::make_shared<ClipboardSync::ClipboardBlobReceiver::CompletedBlob>(std::move(*completed));
                m_impl->PostToTray([this, generation, bulkSessionGeneration, blob]() {
                    if (generation != m_impl->blobGeneration.load(std::memory_order_acquire)
                        || !m_impl->IsCurrentSession(m_impl->controlSession, bulkSessionGeneration)
                        || !m_impl->CanApplyRemoteClipboard()) return;
                    if (!m_impl->stateMachine.OnRemoteBlob(blob->meta)) return;
                    m_impl->CancelBlobSend();
                    m_impl->SyncPasteHotkey();
                    bool applied = false;
                    if (blob->meta.mime == "text/plain")
                    {
                        std::string_view utf8(reinterpret_cast<char const*>(blob->bytes.data()), blob->bytes.size());
                        applied = m_impl->WriteUnicodeTextToClipboard(Util::Utf8ToWide(utf8));
                    }
                    else if (blob->meta.mime == "image/png")
                    {
                        applied = m_impl->WritePngToClipboard(blob->bytes);
                    }
                    if (applied && m_impl->RecordSharedBlob(blob->meta.mime, blob->bytes,
                                                          blob->meta.originHostId, NowEpochSec()))
                        m_impl->NotifyHistoryChanged();
                    m_impl->NotifyUi();
                });
            }
            return;
        }

        if (msgType == PeerProtocol::PeerMessageType::FilePullRequest)
        {
            // 兼容对端经 Bulk 通道发来 0x25 FilePullRequest
            m_impl->PostToTray([this, streamId, payload]() {
                HandleControlMessage(PeerProtocol::PeerMessageType::FilePullRequest, streamId, payload);
            });
            return;
        }

        // 文件/文件夹流式传输（0x26..0x29）：按 streamId O(1) 投递至对应 ReceiveSession 的有界 16 帧串行写盘队列，绝不阻塞 Bulk 读循环
        if (msgType != PeerProtocol::PeerMessageType::FileStreamManifest
            && msgType != PeerProtocol::PeerMessageType::FileTreeEntry
            && msgType != PeerProtocol::PeerMessageType::FileChunkData
            && msgType != PeerProtocol::PeerMessageType::FileStreamEnd)
        {
            return;
        }

        std::shared_ptr<Impl::ReceiveSession> session;
        {
            std::lock_guard<std::mutex> lock(m_impl->recvMutex);
            auto it = m_impl->receiveSessionsByStream.find(streamId);
            if (it == m_impl->receiveSessionsByStream.end()) return;
            session = it->second;
        }
        if (!session || session->aborted.load(std::memory_order_acquire)) return;

        {
            std::unique_lock<std::mutex> ql(session->queueMutex);
            session->queueNotFullCv.wait(ql, [&]() {
                return session->queue.size() < ClipboardSync::kMaxReceiveWriteQueueFrames
                    || session->aborted.load(std::memory_order_acquire)
                    || session->closed
                    || m_impl->stopping.load(std::memory_order_acquire);
            });
            if (session->aborted.load(std::memory_order_acquire)
                || session->closed
                || m_impl->stopping.load(std::memory_order_acquire))
            {
                return;
            }
            session->queue.push_back(Impl::ReceiveQueuedFrame{ msgType, payload });
        }
        session->queueNotEmptyCv.notify_one();
    }

    void Manager::TriggerPasteToDefaultFolder()
    {
        m_impl->TriggerPaste(/*forceDefaultDir=*/true);
    }

    void Manager::TriggerPasteToDirectory(std::wstring const& overrideDestDir)
    {
        m_impl->TriggerPaste(/*forceDefaultDir=*/true, overrideDestDir);
    }

    void Manager::DismissPendingRemoteIndex()
    {
        m_impl->stateMachine.DisarmRemoteIndex();
        m_impl->SyncRustClearRemoteFileIndex();
        m_impl->SyncPasteHotkey();
        m_impl->NotifyUi();
    }

    void Manager::CancelActiveTransfer()
    {
        auto primary = GetTransferSnapshot();
        if (ClipboardSync::IsOngoing(primary.phase) && !primary.transferId.empty())
        {
            (void)CancelTransfer(primary.transferId, "user_cancelled");
            return;
        }
        DismissTransferCapsule();
    }

    void Manager::DismissTransferCapsule()
    {
        bool changed = false;
        {
            std::lock_guard<std::mutex> lock(m_impl->trackerMutex);
            changed = m_impl->multiTracker.DismissAnyTerminal();
        }
        if (changed)
        {
            m_impl->NotifyUi();
        }
    }

    ClipboardSync::TransferSnapshot Manager::GetTransferSnapshot() const
    {
        std::lock_guard<std::mutex> lock(m_impl->trackerMutex);
        return m_impl->multiTracker.PrimarySnapshot();
    }

    std::vector<ClipboardSync::TransferSnapshot> Manager::GetTransferSnapshots() const
    {
        std::lock_guard<std::mutex> lock(m_impl->trackerMutex);
        return m_impl->multiTracker.GetSnapshots();
    }

    bool Manager::PauseTransfer(std::string const& transferId, std::string const& reason)
    {
        return m_impl && m_impl->ApplyPause(transferId, reason, /*notifyPeer=*/true);
    }

    bool Manager::ResumeTransfer(std::string const& transferId, std::string const& reason)
    {
        return m_impl && m_impl->ApplyResume(transferId, reason, /*notifyPeer=*/true);
    }

    bool Manager::CancelTransfer(std::string const& transferId, std::string const& reason)
    {
        return m_impl && m_impl->ApplyCancel(transferId, reason, /*notifyPeer=*/true);
    }

    bool Manager::PauseTransferBySlot(uint32_t slotId, std::string const& reason)
    {
        if (!m_impl) return false;
        std::optional<std::string> tid;
        {
            std::lock_guard<std::mutex> lock(m_impl->trackerMutex);
            tid = m_impl->multiTracker.FindTransferIdBySlot(slotId);
        }
        return tid.has_value() && PauseTransfer(*tid, reason);
    }

    bool Manager::ResumeTransferBySlot(uint32_t slotId, std::string const& reason)
    {
        if (!m_impl) return false;
        std::optional<std::string> tid;
        {
            std::lock_guard<std::mutex> lock(m_impl->trackerMutex);
            tid = m_impl->multiTracker.FindTransferIdBySlot(slotId);
        }
        return tid.has_value() && ResumeTransfer(*tid, reason);
    }

    bool Manager::CancelTransferBySlot(uint32_t slotId, std::string const& reason)
    {
        if (!m_impl) return false;
        std::optional<std::string> tid;
        {
            std::lock_guard<std::mutex> lock(m_impl->trackerMutex);
            tid = m_impl->multiTracker.FindTransferIdBySlot(slotId);
        }
        return tid.has_value() && CancelTransfer(*tid, reason);
    }

    void Manager::DismissTransferBySlot(uint32_t slotId)
    {
        if (!m_impl) return;
        bool changed = false;
        {
            std::lock_guard<std::mutex> lock(m_impl->trackerMutex);
            changed = m_impl->multiTracker.DismissBySlot(slotId);
        }
        if (changed)
        {
            m_impl->NotifyUi();
        }
    }

    std::vector<ClipboardHistorySummary> Manager::GetClipboardHistorySummaries() const
    {
        if (!m_impl) return {};
        return m_impl->historyStore->Summaries();
    }

    bool Manager::CopyClipboardHistoryEntry(uint32_t id)
    {
        if (!m_impl) return false;
        auto payload = m_impl->historyStore->FindPayload(id);
        if (!payload) return false;
        if (payload->isImage)
        {
            return m_impl->WritePngToClipboard(payload->pngBytes, /*fromPeer=*/false);
        }
        return m_impl->WriteUnicodeTextToClipboard(Util::Utf8ToWide(payload->utf8Text), /*fromPeer=*/false);
    }

    void Manager::ClearClipboardHistory()
    {
        if (!m_impl) return;
        if (m_impl->historyStore->ClearInternal())
        {
            m_impl->NotifyHistoryChanged();
            m_impl->NotifyUi();
        }
    }

    void Manager::SyncClipboardHistoryOwner(std::string const& peerHostId, bool syncEnabled)
    {
        if (!m_impl) return;
        if (m_impl->historyStore->SyncOwnerInternal(peerHostId, syncEnabled))
        {
            m_impl->NotifyHistoryChanged();
            m_impl->NotifyUi();
        }
    }

    UiSnapshot Manager::GetUiSnapshot() const
    {
        UiSnapshot out{};
        out.enabled = m_impl->enabled;
        if (m_impl->stateMachine.IsRemoteFileIndexArmed())
        {
            auto const& idx = *m_impl->stateMachine.ArmedRemoteIndex();
            out.pendingRemote.armed = true;
            out.pendingRemote.itemCount = idx.itemCount;
            out.pendingRemote.hasDirectories = idx.hasDirectories;
            out.pendingRemote.knownBytes = idx.knownBytes;
            out.pendingRemote.displayName = FormatIndexHeadline(idx);
        }
        {
            std::lock_guard<std::mutex> lock(m_impl->trackerMutex);
            out.transfer = m_impl->multiTracker.PrimarySnapshot();
        }
        out.transferFallbackDefaultNotice = (out.transfer.phase == ClipboardSync::TransferPhase::Completed)
            && out.transfer.fallbackDefaultNotice;
        return out;
    }

    TransferEngineBackend Manager::GetTransferEngineBackend() const noexcept
    {
        if (!m_impl) return TransferEngineBackend::Legacy;
        try
        {
            std::lock_guard<std::mutex> lock(m_impl->rustBridgeMutex);
            return m_impl->transferEngineBackend;
        }
        catch (...)
        {
            return TransferEngineBackend::Legacy;
        }
    }

    NegotiatedTransferProtocol Manager::NegotiatePeerTransferProtocol(uint64_t peerCapabilityFlags) const noexcept
    {
        if (!m_impl) return NegotiatedTransferProtocol::V2Legacy;
        try
        {
            std::lock_guard<std::mutex> lock(m_impl->rustBridgeMutex);
            if (m_impl->transferEngineBackend != TransferEngineBackend::RustCoreV3)
            {
                return NegotiatedTransferProtocol::V2Legacy;
            }
            if (m_impl->rustBridge.IsInitialized())
            {
                return m_impl->rustBridge.NegotiateProtocol(peerCapabilityFlags);
            }
            return NegotiatedTransferProtocol::V2Legacy;
        }
        catch (...)
        {
            return NegotiatedTransferProtocol::V2Legacy;
        }
    }
} // namespace ClipboardAndFileSync

#else // Non-Windows host stub

namespace ClipboardAndFileSync
{
    struct Manager::Impl
    {
        ClipboardHistoryStore historyStore;
    };
    Manager::Manager() : m_impl(std::make_unique<Impl>()) {}
    Manager::~Manager() = default;
    void Manager::Stop() {}
    void Manager::SetEnabled(bool) {}
    void Manager::SetDefaultPasteDirectory(std::wstring) {}
    void Manager::SetPeerConnectionState(bool, bool, std::string, uint64_t, uint64_t) {}
    TransferEngineBackend Manager::GetTransferEngineBackend() const noexcept
    {
        return ResolveTransferEngineBackendFromEnv();
    }
    NegotiatedTransferProtocol Manager::NegotiatePeerTransferProtocol(uint64_t peerCapabilityFlags) const noexcept
    {
        if (ResolveTransferEngineBackendFromEnv() != TransferEngineBackend::RustCoreV3)
        {
            return NegotiatedTransferProtocol::V2Legacy;
        }
        return (peerCapabilityFlags & kCapFilePullStream) != 0ull
            ? NegotiatedTransferProtocol::V3RustBlake3Lz4
            : NegotiatedTransferProtocol::V2Legacy;
    }
    void Manager::AuthorizeDragToken(std::string const&, std::string const&, std::vector<std::filesystem::path> const&) {}
    void Manager::RevokeDragToken(std::string const&) {}
    void Manager::ClearRemoteDragSession() {}
    void Manager::TriggerReverseDragDropReceive(ClipboardSync::DragSessionSyncPayload const&, int, int) {}
    uint64_t Manager::ClipboardEnabledEpoch() const noexcept { return 0; }
    uint64_t Manager::ClockWatermark() const { return 0; }
    void Manager::ObserveClock(uint64_t) {}
    void Manager::HandleClipboardClockHello(uint64_t, uint64_t) {}
    void Manager::HandleClipboardUpdate() {}
    bool Manager::HandleHotkey(int) { return false; }
    void Manager::Tick() {}
    void Manager::HandleControlMessage(PeerProtocol::PeerMessageType, uint16_t, std::vector<uint8_t> const&) {}
    void Manager::HandleBulkMessage(PeerProtocol::PeerMessageType, uint16_t, std::vector<uint8_t> const&, uint64_t) {}
    void Manager::TriggerPasteToDefaultFolder() {}
    void Manager::TriggerPasteToDirectory(std::wstring const&) {}
    void Manager::DismissPendingRemoteIndex() {}
    void Manager::CancelActiveTransfer() {}
    void Manager::DismissTransferCapsule() {}
    ClipboardSync::TransferSnapshot Manager::GetTransferSnapshot() const { return {}; }
    std::vector<ClipboardSync::TransferSnapshot> Manager::GetTransferSnapshots() const { return {}; }
    bool Manager::PauseTransfer(std::string const&, std::string const&) { return false; }
    bool Manager::ResumeTransfer(std::string const&, std::string const&) { return false; }
    bool Manager::CancelTransfer(std::string const&, std::string const&) { return false; }
    bool Manager::PauseTransferBySlot(uint32_t, std::string const&) { return false; }
    bool Manager::ResumeTransferBySlot(uint32_t, std::string const&) { return false; }
    bool Manager::CancelTransferBySlot(uint32_t, std::string const&) { return false; }
    void Manager::DismissTransferBySlot(uint32_t) {}
    std::vector<ClipboardHistorySummary> Manager::GetClipboardHistorySummaries() const
    {
        if (!m_impl) return {};
        return m_impl->historyStore.Summaries();
    }
    bool Manager::CopyClipboardHistoryEntry(uint32_t) { return false; }
    void Manager::ClearClipboardHistory()
    {
        if (m_impl) m_impl->historyStore.Clear();
    }
    void Manager::SyncClipboardHistoryOwner(std::string const& peerHostId, bool syncEnabled)
    {
        if (m_impl) m_impl->historyStore.SyncOwner(peerHostId, syncEnabled);
    }
    UiSnapshot Manager::GetUiSnapshot() const { return {}; }
    void OpenFolderAndSelectPath(std::wstring const&, std::wstring const&) {}
    std::optional<std::wstring> PickFolderDialog(void*, std::wstring const&) { return std::nullopt; }
    std::wstring DefaultPasteDirectoryPath() { return {}; }
} // namespace ClipboardAndFileSync

#endif
