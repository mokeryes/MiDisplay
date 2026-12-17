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
#include <wrl/client.h>

#include "AppLogger.h"
#include "Util.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <cwchar>
#include <filesystem>
#include <mutex>
#include <thread>

#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "oleaut32.lib")
#pragma comment(lib, "uuid.lib")
#pragma comment(lib, "gdiplus.lib")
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

        bool FindPngEncoderClsid(CLSID& outClsid)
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
                if (codecs[i].MimeType && std::wcscmp(codecs[i].MimeType, L"image/png") == 0)
                {
                    outClsid = codecs[i].Clsid;
                    return true;
                }
            }
            return false;
        }

        std::optional<std::vector<uint8_t>> EncodeGdiplusBitmapToPng(Gdiplus::Bitmap* bmp)
        {
            if (!bmp || bmp->GetLastStatus() != Gdiplus::Ok) return std::nullopt;
            CLSID pngClsid{};
            if (!FindPngEncoderClsid(pngClsid)) return std::nullopt;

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
        ClipboardSync::TransferProgressTracker progressTracker;

        // 独立跨设备拖拽授权槽（叶子锁 dragTokenMutex，完全隔离于常规剪贴板 stateMachine）
        mutable std::mutex dragTokenMutex;
        DragFileTokenSlot dragFileToken;

        // 目标端活跃远端拖拽会话（仅在托盘线程访问）
        std::optional<ClipboardSync::DragSessionSyncPayload> activeRemoteDrag;
        bool completedFallbackDefaultNotice{ false };

        // 并发发送状态
        std::mutex sendMutex;
        std::thread sendThread;
        std::atomic<bool> sendCancelFlag{ false };
        std::string activeSendTransferId;
        uint64_t sendStreamEndSentAtMs{ 0 };

        // 并发 Bulk 接收状态（由 Bulk 读取线程写入，受 bulkMutex 保护）
        std::mutex bulkMutex;
        ClipboardSync::ClipboardBlobReceiver blobReceiver;
        std::unique_ptr<ClipboardSync::FileTransferReceiver> fileReceiver;
        uint16_t activeRecvStreamId{ 0 };
        std::string activeRecvTransferId;
        ClipboardSync::PasteTargetKind activeRecvTargetKind{ ClipboardSync::PasteTargetKind::OtherApp };
        bool activeRecvIsDragDrop{ false };
        bool activeRecvFallbackDefault{ false };
        std::wstring activeRecvDestDir;
        uint64_t lastProgressFeedbackMs{ 0 };

        // 剪贴板 Blob 异步发送线程
        std::mutex blobSendMutex;
        std::thread blobSendThread;
        std::atomic<bool> stopping{ false };
        std::atomic<uint16_t> nextStreamId{ 100 };

        uint16_t AllocateStreamId() noexcept
        {
            uint16_t id = nextStreamId.fetch_add(1, std::memory_order_relaxed);
            if (id == 0) id = nextStreamId.fetch_add(1, std::memory_order_relaxed);
            return id;
        }

        void PostToTray(std::function<void()> fn)
        {
            if (callbacks.dispatchToTray && !stopping.load(std::memory_order_acquire))
            {
                callbacks.dispatchToTray(std::move(fn));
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

        void UpdateTimerNeed()
        {
            if (!callbacks.onTransferTimerNeeded) return;
            auto phase = progressTracker.Snapshot().phase;
            bool need = (phase == ClipboardSync::TransferPhase::Running)
                || (phase == ClipboardSync::TransferPhase::Completed)
                || (phase == ClipboardSync::TransferPhase::Failed)
                || (hotkeySuspendUntilMs > 0);
            callbacks.onTransferTimerNeeded(need);
        }

        void SyncPasteHotkey()
        {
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

        void JoinSendThread()
        {
            std::thread toJoin;
            {
                std::lock_guard<std::mutex> lock(sendMutex);
                sendCancelFlag.store(true, std::memory_order_release);
                toJoin.swap(sendThread);
                activeSendTransferId.clear();
            }
            if (toJoin.joinable())
            {
                toJoin.join();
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

        void AbortReceiverLocked(std::string const& reason)
        {
            if (fileReceiver)
            {
                fileReceiver->AbortAndCleanup(reason);
                fileReceiver.reset();
            }
            activeRecvStreamId = 0;
            activeRecvTransferId.clear();
            activeRecvIsDragDrop = false;
            activeRecvFallbackDefault = false;
        }

        std::optional<std::vector<std::filesystem::path>> ValidateDragToken(std::string_view token, uint64_t nowMs) const
        {
            std::lock_guard<std::mutex> lock(dragTokenMutex);
            return dragFileToken.Validate(token, nowMs);
        }

        void NotifyRemoteDragVisual(bool active, ClipboardSync::DragFileIconKind iconKind, int itemCount) const
        {
            if (callbacks.onRemoteDragVisualChanged)
            {
                callbacks.onRemoteDragVisualChanged(active, iconKind, itemCount);
            }
        }

        bool WriteUnicodeTextToClipboard(std::wstring const& wide, std::string const& utf8HashHex)
        {
            if (!OpenClipboardWithRetry(listenerHwnd)) return false;
            EmptyClipboard();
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
                if (!SetClipboardData(CF_UNICODETEXT, hMem))
                {
                    GlobalFree(hMem);
                }
            }
            else
            {
                GlobalFree(hMem);
            }
            CloseClipboard();
            stateMachine.RecordSelfWrite(GetClipboardSequenceNumber(), utf8HashHex);
            return true;
        }

        bool WritePngToClipboard(std::vector<uint8_t> const& pngBytes, std::string const& sha256Hex)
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
            EmptyClipboard();
            auto const& fmts = ClipboardFormats::Get();
            if (hPng && fmts.png != 0)
            {
                if (!SetClipboardData(fmts.png, hPng)) GlobalFree(hPng);
            }
            else if (hPng)
            {
                GlobalFree(hPng);
            }
            if (hDib)
            {
                if (!SetClipboardData(CF_DIB, hDib)) GlobalFree(hDib);
            }
            CloseClipboard();
            stateMachine.RecordSelfWrite(GetClipboardSequenceNumber(), sha256Hex);
            return true;
        }

        bool WriteFilesHdropToClipboard(std::vector<std::filesystem::path> const& paths)
        {
            if (paths.empty()) return false;
            std::wstring multiSz;
            std::string hashInput;
            for (auto const& p : paths)
            {
                std::wstring w = p.wstring();
                if (w.empty()) continue;
                multiSz.append(w);
                multiSz.push_back(L'\0');
                hashInput.append(Util::WideToUtf8(w));
                hashInput.push_back('\n');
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
            EmptyClipboard();
            if (!SetClipboardData(CF_HDROP, hDrop))
            {
                GlobalFree(hDrop);
                CloseClipboard();
                return false;
            }
            CloseClipboard();
            stateMachine.RecordSelfWrite(GetClipboardSequenceNumber(), ClipboardSync::Sha256Hex(hashInput));
            return true;
        }

        void StartBlobSendAsync(uint64_t clock, std::string mime, std::vector<uint8_t> bytes)
        {
            if (!bulkConnected || !callbacks.sendBulkMessage || bytes.empty()) return;
            JoinBlobSendThread();

            uint16_t streamId = AllocateStreamId();
            std::string originHostId = stateMachine.LocalHostId();
            auto sendBulk = callbacks.sendBulkMessage;

            std::lock_guard<std::mutex> lock(blobSendMutex);
            blobSendThread = std::thread([this, clock, mime = std::move(mime), bytes = std::move(bytes), streamId, originHostId, sendBulk]() {
                if (stopping.load(std::memory_order_acquire)) return;

                ClipboardSync::ClipboardBlobStartPayload start{};
                start.clock = clock;
                start.originHostId = originHostId;
                start.mime = mime;
                start.totalBytes = bytes.size();
                start.sha256 = ClipboardSync::Sha256Hex(bytes.data(), bytes.size());

                std::string startJson = ClipboardSync::SerializeClipboardBlobStart(start);
                if (!sendBulk(
                        PeerProtocol::PeerMessageType::ClipboardBlobStart,
                        reinterpret_cast<uint8_t const*>(startJson.data()),
                        startJson.size(),
                        streamId))
                {
                    return;
                }

                bool ok = true;
                size_t offset = 0;
                while (offset < bytes.size())
                {
                    if (stopping.load(std::memory_order_acquire)) { ok = false; break; }
                    size_t chunk = (std::min)(ClipboardSync::kChunkSizeBytes, bytes.size() - offset);
                    if (!sendBulk(
                            PeerProtocol::PeerMessageType::ClipboardBlobChunk,
                            bytes.data() + offset,
                            chunk,
                            streamId))
                    {
                        ok = false;
                        break;
                    }
                    offset += chunk;
                }

                ClipboardSync::ClipboardBlobEndPayload end{ clock, ok };
                std::string endJson = ClipboardSync::SerializeClipboardBlobEnd(end);
                sendBulk(
                    PeerProtocol::PeerMessageType::ClipboardBlobEnd,
                    reinterpret_cast<uint8_t const*>(endJson.data()),
                    endJson.size(),
                    streamId);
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

        void TriggerDragDropReceive(
            ClipboardSync::DragSessionSyncPayload const& drag,
            DetectedDropTarget const& dropTarget)
        {
            if (!controlConnected || !bulkConnected || drag.token.empty())
            {
                return;
            }

            uint64_t nowMs = NowSteadyMs();
            if (progressTracker.Snapshot().phase == ClipboardSync::TransferPhase::Running)
            {
                progressTracker.RevealCapsule(nowMs);
                NotifyUi();
                return;
            }

            std::error_code dirEc;
            std::filesystem::create_directories(std::filesystem::path(dropTarget.destDir), dirEc);

            std::string transferId = ClipboardSync::GenerateTransferId();
            uint16_t streamId = AllocateStreamId();
            std::wstring headlineW = FormatDragHeadline(drag);
            ClipboardSync::PasteTargetKind pasteKind =
                (dropTarget.kind == DropTargetKind::Desktop)
                ? ClipboardSync::PasteTargetKind::Desktop
                : ((dropTarget.kind == DropTargetKind::Explorer)
                    ? ClipboardSync::PasteTargetKind::Explorer
                    : ClipboardSync::PasteTargetKind::OtherApp);
            bool const isFallback = (dropTarget.kind == DropTargetKind::FallbackDefault);

            {
                std::lock_guard<std::mutex> lock(bulkMutex);
                AbortReceiverLocked("superseded");
                fileReceiver = std::make_unique<ClipboardSync::FileTransferReceiver>(
                    transferId,
                    std::filesystem::path(dropTarget.destDir),
                    /*sanitizeForWindows=*/true,
                    &QueryWin32FreeDiskSpace);
                activeRecvStreamId = streamId;
                activeRecvTransferId = transferId;
                activeRecvTargetKind = pasteKind;
                activeRecvIsDragDrop = true;
                activeRecvFallbackDefault = isFallback;
                activeRecvDestDir = dropTarget.destDir;
                lastProgressFeedbackMs = nowMs;
            }

            sendStreamEndSentAtMs = 0;
            completedFallbackDefaultNotice = false;
            progressTracker.Begin(
                transferId,
                ClipboardSync::TransferDirection::Receiving,
                Util::WideToUtf8(headlineW),
                pasteKind,
                Util::WideToUtf8(dropTarget.destDir),
                nowMs,
                (std::max)(1, drag.itemCount),
                drag.knownBytes,
                !drag.hasDirectories);

            std::string kindTag = (dropTarget.kind == DropTargetKind::Desktop)
                ? "desktop"
                : ((dropTarget.kind == DropTargetKind::Explorer) ? "explorer" : "fallback_default");
            MiDisplay::AppLogger::Shared().Info(
                "[DRAG-DROP] pull_start dragId=" + drag.dragId
                + " transferId=" + transferId
                + " target=" + kindTag
                + " dest=" + Util::WideToUtf8(dropTarget.destDir)
                + " count=" + std::to_string((std::max)(1, drag.itemCount))
                + " knownBytes=" + std::to_string(drag.knownBytes),
                MiDisplay::LogCategory::App);

            ClipboardSync::FilePullRequestPayload req{};
            req.transferId = transferId;
            req.token = drag.token;
            req.streamId = streamId;
            req.targetOs = "windows";
            if (callbacks.sendControlJson)
            {
                callbacks.sendControlJson(
                    PeerProtocol::PeerMessageType::FilePullRequest,
                    ClipboardSync::SerializeFilePullRequest(req),
                    0);
            }
            NotifyUi();
        }

        void TriggerPaste(bool forceDefaultDir)
        {
            if (!enabled || !controlConnected || !bulkConnected) return;
            auto const& armedOpt = stateMachine.ArmedRemoteIndex();
            if (!armedOpt.has_value() || armedOpt->cleared || armedOpt->token.empty()) return;

            uint64_t nowMs = NowSteadyMs();
            if (progressTracker.Snapshot().phase == ClipboardSync::TransferPhase::Running)
            {
                // 传输已在进行中：不重复发起，保持悬浮胶囊常驻可见
                progressTracker.RevealCapsule(nowMs);
                NotifyUi();
                return;
            }

            auto target = DetectPasteTarget(forceDefaultDir);
            std::error_code dirEc;
            std::filesystem::create_directories(std::filesystem::path(target.destDir), dirEc);

            std::string transferId = ClipboardSync::GenerateTransferId();
            uint16_t streamId = AllocateStreamId();
            std::wstring headlineW = FormatIndexHeadline(*armedOpt);

            {
                std::lock_guard<std::mutex> lock(bulkMutex);
                AbortReceiverLocked("superseded");
                fileReceiver = std::make_unique<ClipboardSync::FileTransferReceiver>(
                    transferId,
                    std::filesystem::path(target.destDir),
                    /*sanitizeForWindows=*/true,
                    &QueryWin32FreeDiskSpace);
                activeRecvStreamId = streamId;
                activeRecvTransferId = transferId;
                activeRecvTargetKind = target.kind;
                activeRecvIsDragDrop = false;
                activeRecvFallbackDefault = false;
                activeRecvDestDir = target.destDir;
                lastProgressFeedbackMs = nowMs;
            }

            sendStreamEndSentAtMs = 0;
            completedFallbackDefaultNotice = false;
            progressTracker.Begin(
                transferId,
                ClipboardSync::TransferDirection::Receiving,
                Util::WideToUtf8(headlineW),
                target.kind,
                Util::WideToUtf8(target.destDir),
                nowMs,
                armedOpt->itemCount,
                armedOpt->knownBytes,
                !armedOpt->hasDirectories);

            ClipboardSync::FilePullRequestPayload req{};
            req.transferId = transferId;
            req.token = armedOpt->token;
            req.streamId = streamId;
            req.targetOs = "windows";
            if (callbacks.sendControlJson)
            {
                callbacks.sendControlJson(
                    PeerProtocol::PeerMessageType::FilePullRequest,
                    ClipboardSync::SerializeFilePullRequest(req),
                    0);
            }
            NotifyUi();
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
        m_impl->stopping.store(false, std::memory_order_release);
        m_impl->listenerHwnd = listenerHwnd;
        m_impl->enabled = enabled;
        m_impl->defaultPasteDir = defaultPasteDir.empty() ? DefaultPasteDirectoryPath() : std::move(defaultPasteDir);
        m_impl->callbacks = std::move(callbacks);
        m_impl->stateMachine.SetLocalHostId(std::move(localHostId));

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
        if (!m_impl) return;
        m_impl->stopping.store(true, std::memory_order_release);
        m_impl->sendStreamEndSentAtMs = 0;
        m_impl->JoinSendThread();
        m_impl->JoinBlobSendThread();
        {
            std::lock_guard<std::mutex> lock(m_impl->bulkMutex);
            m_impl->AbortReceiverLocked("shutdown");
            m_impl->blobReceiver.Reset();
        }
        {
            std::lock_guard<std::mutex> lock(m_impl->dragTokenMutex);
            m_impl->dragFileToken.Revoke();
        }
        if (m_impl->activeRemoteDrag.has_value())
        {
            m_impl->activeRemoteDrag.reset();
            m_impl->NotifyRemoteDragVisual(false, ClipboardSync::DragFileIconKind::Generic, 0);
        }
        m_impl->completedFallbackDefaultNotice = false;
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
        if (m_impl->enabled == enabled) return;
        m_impl->enabled = enabled;
        if (!enabled)
        {
            m_impl->stateMachine.DisarmRemoteIndex();
            CancelActiveTransfer();
        }
        m_impl->SyncPasteHotkey();
        m_impl->NotifyUi();
    }

    void Manager::SetDefaultPasteDirectory(std::wstring dir)
    {
        m_impl->defaultPasteDir = dir.empty() ? DefaultPasteDirectoryPath() : std::move(dir);
    }

    void Manager::SetPeerConnectionState(bool controlConnected, bool bulkConnected, std::string peerOs)
    {
        bool wasConnected = m_impl->controlConnected;
        m_impl->controlConnected = controlConnected;
        m_impl->bulkConnected = bulkConnected;
        if (!peerOs.empty()) m_impl->peerOs = std::move(peerOs);

        if (wasConnected && !controlConnected)
        {
            // 对端断线：立即清理暂存 .midisplay-part 并解除 Ctrl+V 拦截
            m_impl->sendStreamEndSentAtMs = 0;
            m_impl->JoinSendThread();
            {
                std::lock_guard<std::mutex> lock(m_impl->bulkMutex);
                m_impl->AbortReceiverLocked("peer_disconnected");
                m_impl->blobReceiver.Reset();
            }
            if (m_impl->progressTracker.Snapshot().phase == ClipboardSync::TransferPhase::Running)
            {
                m_impl->progressTracker.MarkFailed(NowSteadyMs(), "对端连接已断开");
            }
            m_impl->stateMachine.DisarmRemoteIndex();
            {
                std::lock_guard<std::mutex> lock(m_impl->dragTokenMutex);
                m_impl->dragFileToken.Revoke();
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
        {
            std::lock_guard<std::mutex> lock(m_impl->dragTokenMutex);
            m_impl->dragFileToken.Authorize(token, dragId, paths, NowSteadyMs(), kDragFileTokenTtlMs);
        }
        MiDisplay::AppLogger::Shared().Info(
            "[DRAG-TOKEN] authorize dragId=" + dragId + " items=" + std::to_string(paths.size()),
            MiDisplay::LogCategory::App);
    }

    void Manager::RevokeDragToken(std::string const& dragId)
    {
        if (!m_impl) return;
        {
            std::lock_guard<std::mutex> lock(m_impl->dragTokenMutex);
            m_impl->dragFileToken.Revoke(dragId);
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

    void Manager::HandleClipboardUpdate()
    {
        DWORD seq = GetClipboardSequenceNumber();
        if (m_impl->stateMachine.IsSelfWrite(seq))
        {
            return;
        }

        // 本机发生真实复制行为：无论同步开关或连线状态，首先立即失效 RemoteFileIndex 归还原生 Ctrl+V
        bool hadArmed = m_impl->stateMachine.IsRemoteFileIndexArmed();
        if (!m_impl->enabled || !m_impl->controlConnected)
        {
            if (hadArmed)
            {
                m_impl->stateMachine.OnLocalNonSyncCopy();
                m_impl->SyncPasteHotkey();
                m_impl->NotifyUi();
            }
            return;
        }

        if (!OpenClipboardWithRetry(m_impl->listenerHwnd))
        {
            return;
        }

        auto const& fmts = ClipboardFormats::Get();

        // 隐私过滤：1Password / Bitwarden / Windows 剪贴板历史排除标记绝不同步
        if (fmts.excludeMonitor != 0 && IsClipboardFormatAvailable(fmts.excludeMonitor) != FALSE)
        {
            CloseClipboard();
            m_impl->stateMachine.OnLocalNonSyncCopy();
            m_impl->SyncPasteHotkey();
            if (hadArmed) m_impl->NotifyUi();
            return;
        }
        if (fmts.canIncludeHistory != 0 && IsClipboardFormatAvailable(fmts.canIncludeHistory) != FALSE)
        {
            HANDLE hFlag = GetClipboardData(fmts.canIncludeHistory);
            bool blocked = false;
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
                m_impl->SyncPasteHotkey();
                if (hadArmed) m_impl->NotifyUi();
                return;
            }
        }

        // 分类 1：CF_HDROP（1..N 个任意大小文件/文件夹，仅顶层 stat，<0.2ms 广播 0x24 索引）
        if (IsClipboardFormatAvailable(CF_HDROP) != FALSE)
        {
            std::vector<std::filesystem::path> paths;
            std::string hashInput;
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
                        hashInput.append(Util::WideToUtf8(buf));
                        hashInput.push_back('\n');
                    }
                }
            }
            CloseClipboard();

            if (paths.empty())
            {
                m_impl->stateMachine.OnLocalNonSyncCopy();
                m_impl->SyncPasteHotkey();
                if (hadArmed) m_impl->NotifyUi();
                return;
            }

            std::string contentHash = ClipboardSync::Sha256Hex(hashInput);
            if (m_impl->stateMachine.IsSelfWrite(seq, contentHash))
            {
                return;
            }
            m_impl->stateMachine.ClearSelfWriteHashOnly();

            std::string token = ClipboardSync::GenerateCapabilityToken();
            uint64_t clock = m_impl->stateMachine.OnLocalCopyFiles(token, paths);
            m_impl->SyncPasteHotkey();

            auto idx = ClipboardSync::BuildRemoteFileIndex(paths, clock, m_impl->stateMachine.LocalHostId(), token);
            if (m_impl->callbacks.sendControlJson)
            {
                m_impl->callbacks.sendControlJson(
                    PeerProtocol::PeerMessageType::RemoteFileIndex,
                    ClipboardSync::SerializeRemoteFileIndex(idx),
                    0);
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
                std::string sha = ClipboardSync::Sha256Hex(pngBytes->data(), pngBytes->size());
                if (m_impl->stateMachine.IsSelfWrite(seq, sha)) return;
                m_impl->stateMachine.ClearSelfWriteHashOnly();

                uint64_t clock = m_impl->stateMachine.OnLocalCopyBlob();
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
                    m_impl->SyncPasteHotkey();
                    m_impl->NotifyUi();
                }
                return;
            }

            std::string sha = ClipboardSync::Sha256Hex(utf8);
            if (m_impl->stateMachine.IsSelfWrite(seq, sha)) return;
            m_impl->stateMachine.ClearSelfWriteHashOnly();

            uint64_t clock = m_impl->stateMachine.OnLocalCopyText();
            m_impl->SyncPasteHotkey();

            if (utf8.size() <= ClipboardSync::kInlineTextLimitBytes)
            {
                ClipboardSync::ClipboardTextPayload pkt{ clock, m_impl->stateMachine.LocalHostId(), std::move(utf8) };
                if (m_impl->callbacks.sendControlJson)
                {
                    m_impl->callbacks.sendControlJson(
                        PeerProtocol::PeerMessageType::ClipboardText,
                        ClipboardSync::SerializeClipboardText(pkt),
                        0);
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
        bool changed = false;

        // 聊天应用 <250ms 直贴回放短暂挂起热键结束 -> 恢复动态注册
        if (m_impl->hotkeySuspendUntilMs > 0 && nowMs >= m_impl->hotkeySuspendUntilMs)
        {
            m_impl->hotkeySuspendUntilMs = 0;
            m_impl->SyncPasteHotkey();
        }

        auto prev = m_impl->progressTracker.Snapshot();
        if (prev.phase == ClipboardSync::TransferPhase::Running)
        {
            m_impl->progressTracker.TickCapsuleVisibility(nowMs);
            if (prev.direction == ClipboardSync::TransferDirection::Sending
                && m_impl->sendStreamEndSentAtMs > 0
                && nowMs >= m_impl->sendStreamEndSentAtMs
                && (nowMs - m_impl->sendStreamEndSentAtMs) >= ClipboardSync::kSenderCompleteAckTimeoutMs)
            {
                m_impl->sendStreamEndSentAtMs = 0;
                {
                    std::lock_guard<std::mutex> lock(m_impl->sendMutex);
                    if (m_impl->activeSendTransferId == prev.transferId)
                    {
                        m_impl->activeSendTransferId.clear();
                    }
                }
                m_impl->progressTracker.MarkCompleted(nowMs);
                changed = true;
            }
            auto cur = m_impl->progressTracker.Snapshot();
            if (cur.capsuleVisible != prev.capsuleVisible || cur.capsuleCollapsed != prev.capsuleCollapsed)
            {
                changed = true;
            }
        }
        else if (prev.phase == ClipboardSync::TransferPhase::Completed)
        {
            // 默认目录回退提示停留 6.0 秒；常规完成态小文件 (<250ms) 停留 1 秒，普通/大文件停留 3 秒
            uint64_t holdMs = m_impl->completedFallbackDefaultNotice
                ? kFallbackDefaultBannerHoldMs
                : prev.CompleteBannerHoldMs();
            if (prev.completedAtMs > 0 && nowMs >= prev.completedAtMs
                && (nowMs - prev.completedAtMs) >= holdMs)
            {
                m_impl->completedFallbackDefaultNotice = false;
                m_impl->progressTracker.Reset();
                changed = true;
            }
        }
        else if (prev.phase == ClipboardSync::TransferPhase::Failed)
        {
            // 告警态保留 6 秒后收起胶囊
            if (prev.completedAtMs > 0 && nowMs >= prev.completedAtMs
                && (nowMs - prev.completedAtMs) >= ClipboardSync::kFailedBannerHoldMs)
            {
                m_impl->completedFallbackDefaultNotice = false;
                m_impl->progressTracker.Reset();
                changed = true;
            }
        }

        if (changed)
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

        switch (msgType)
        {
        case PeerProtocol::PeerMessageType::ClipboardText:
        {
            if (!m_impl->enabled) return;
            auto pkt = ClipboardSync::ParseClipboardText(json);
            if (!pkt) return;
            if (m_impl->stateMachine.OnRemoteText(*pkt))
            {
                m_impl->SyncPasteHotkey();
                m_impl->WriteUnicodeTextToClipboard(Util::Utf8ToWide(pkt->text), ClipboardSync::Sha256Hex(pkt->text));
                m_impl->NotifyUi();
            }
            break;
        }
        case PeerProtocol::PeerMessageType::RemoteFileIndex:
        {
            if (!m_impl->enabled) return;
            auto pkt = ClipboardSync::ParseRemoteFileIndex(json);
            if (!pkt) return;
            if (m_impl->stateMachine.OnRemoteFileIndex(*pkt))
            {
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

            // 先查常规剪贴板槽，未命中则查独立 m_dragFileToken（零剪贴板污染、不覆写既有 Ctrl+V 索引）
            auto pathsOpt = m_impl->enabled ? m_impl->stateMachine.ValidatePullToken(req.token) : std::nullopt;
            if (!pathsOpt)
            {
                pathsOpt = m_impl->ValidateDragToken(req.token, NowSteadyMs());
            }
            if (!pathsOpt || pathsOpt->empty() || !m_impl->bulkConnected)
            {
                ClipboardSync::FileStreamManifestPayload errMf{};
                errMf.transferId = req.transferId;
                errMf.ok = false;
                errMf.error = !m_impl->bulkConnected ? "bulk_disconnected" : "invalid_or_expired_token";
                errMf.manifestFinal = true;
                std::string errJson = ClipboardSync::SerializeFileStreamManifest(errMf);
                if (m_impl->callbacks.sendBulkMessage)
                {
                    m_impl->callbacks.sendBulkMessage(
                        PeerProtocol::PeerMessageType::FileStreamManifest,
                        reinterpret_cast<uint8_t const*>(errJson.data()),
                        errJson.size(),
                        req.streamId);
                }
                return;
            }

            // 源端立即（0ms）启动并发流式发送，并在本机也投影发送进度！
            m_impl->JoinSendThread();
            m_impl->completedFallbackDefaultNotice = false;
            auto paths = std::move(*pathsOpt);
            auto idx = ClipboardSync::BuildRemoteFileIndex(paths, m_impl->stateMachine.CurrentClock(), m_impl->stateMachine.LocalHostId(), req.token);
            std::wstring headlineW = FormatIndexHeadline(idx);
            uint64_t nowMs = NowSteadyMs();

            m_impl->sendStreamEndSentAtMs = 0;
            m_impl->progressTracker.Begin(
                req.transferId,
                ClipboardSync::TransferDirection::Sending,
                Util::WideToUtf8(headlineW),
                ClipboardSync::PasteTargetKind::OtherApp,
                "",
                nowMs,
                idx.itemCount,
                idx.knownBytes,
                !idx.hasDirectories);
            m_impl->NotifyUi();

            std::lock_guard<std::mutex> lock(m_impl->sendMutex);
            m_impl->sendCancelFlag.store(false, std::memory_order_release);
            m_impl->activeSendTransferId = req.transferId;
            auto sendBulk = m_impl->callbacks.sendBulkMessage;

            m_impl->sendThread = std::thread([this, req, paths = std::move(paths), sendBulk]() {
                uint64_t lastUiNotifyMs = 0;
                auto res = ClipboardSync::StreamFilesToPeer(
                    req.transferId,
                    paths,
                    req.targetOs,
                    [sendBulk, streamId = req.streamId](PeerProtocol::PeerMessageType t, std::vector<uint8_t> const& data) -> bool {
                        return sendBulk && sendBulk(t, data.data(), data.size(), streamId);
                    },
                    &m_impl->sendCancelFlag,
                    [this, &lastUiNotifyMs, transferId = req.transferId](
                        uint64_t bytesSent, uint64_t totalBytes, int filesSent, int totalFiles, bool manifestFinal) {
                        uint64_t now = NowSteadyMs();
                        if (now - lastUiNotifyMs < 150 && bytesSent < totalBytes) return;
                        lastUiNotifyMs = now;
                        m_impl->PostToTray([this, transferId, now, bytesSent, totalBytes, filesSent, totalFiles, manifestFinal]() {
                            if (m_impl->progressTracker.Snapshot().transferId == transferId
                                && m_impl->progressTracker.Snapshot().phase == ClipboardSync::TransferPhase::Running)
                            {
                                m_impl->progressTracker.Update(now, bytesSent, totalBytes, filesSent, totalFiles, manifestFinal);
                                m_impl->NotifyUi();
                            }
                        });
                    });

                m_impl->PostToTray([this, req, res]() {
                    if (m_impl->progressTracker.Snapshot().transferId != req.transferId) return;
                    if (m_impl->progressTracker.Snapshot().phase != ClipboardSync::TransferPhase::Running) return;
                    uint64_t now = NowSteadyMs();
                    if (res.ok)
                    {
                        // 等待接收端校验原子落盘后发回 complete_ack 再切 Completed（附 15s 保底超时）
                        m_impl->progressTracker.Update(now, res.bytesSent, res.bytesSent, res.filesSent, res.filesSent, true);
                        m_impl->sendStreamEndSentAtMs = now;
                    }
                    else if (res.cancelled)
                    {
                        m_impl->sendStreamEndSentAtMs = 0;
                        m_impl->progressTracker.MarkCancelled(now);
                    }
                    else
                    {
                        m_impl->sendStreamEndSentAtMs = 0;
                        m_impl->progressTracker.MarkFailed(now, res.error.empty() ? "发送失败" : res.error);
                    }
                    m_impl->NotifyUi();
                });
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
                bool matchedSend = false;
                {
                    std::lock_guard<std::mutex> lock(m_impl->sendMutex);
                    if (m_impl->activeSendTransferId == ctrl.transferId)
                    {
                        m_impl->sendCancelFlag.store(true, std::memory_order_release);
                        matchedSend = true;
                    }
                }
                if (matchedSend)
                {
                    m_impl->sendStreamEndSentAtMs = 0;
                    std::string errMsg = (ctrl.reason == "insufficient_space")
                        ? "对端磁盘空间不足"
                        : (ctrl.reason == "user_cancelled" ? "" : "传输已取消");
                    if (errMsg.empty()) m_impl->progressTracker.MarkCancelled(NowSteadyMs());
                    else m_impl->progressTracker.MarkFailed(NowSteadyMs(), errMsg);
                    m_impl->NotifyUi();
                }

                bool matchedRecv = false;
                {
                    std::lock_guard<std::mutex> lock(m_impl->bulkMutex);
                    if (m_impl->activeRecvTransferId == ctrl.transferId)
                    {
                        m_impl->AbortReceiverLocked(ctrl.reason.empty() ? "peer_cancelled" : ctrl.reason);
                        matchedRecv = true;
                    }
                }
                if (matchedRecv)
                {
                    m_impl->progressTracker.MarkCancelled(NowSteadyMs());
                    m_impl->NotifyUi();
                }
            }
            else if (ctrl.action == "progress")
            {
                auto const& snap = m_impl->progressTracker.Snapshot();
                if (snap.transferId == ctrl.transferId
                    && snap.direction == ClipboardSync::TransferDirection::Sending
                    && snap.phase == ClipboardSync::TransferPhase::Running)
                {
                    uint64_t mergedBytes = (std::max)(snap.bytesDone, ctrl.bytesDone);
                    uint64_t mergedTotal = ctrl.totalBytes > 0 ? ctrl.totalBytes : snap.totalBytes;
                    m_impl->progressTracker.Update(
                        NowSteadyMs(),
                        mergedBytes,
                        mergedTotal,
                        snap.filesDone,
                        snap.totalFiles,
                        snap.manifestFinal);
                    m_impl->NotifyUi();
                }
            }
            else if (ctrl.action == "complete_ack")
            {
                auto const snap = m_impl->progressTracker.Snapshot();
                if (snap.transferId == ctrl.transferId
                    && snap.direction == ClipboardSync::TransferDirection::Sending
                    && snap.phase == ClipboardSync::TransferPhase::Running)
                {
                    uint64_t now = NowSteadyMs();
                    m_impl->sendStreamEndSentAtMs = 0;
                    {
                        std::lock_guard<std::mutex> lock(m_impl->sendMutex);
                        if (m_impl->activeSendTransferId == ctrl.transferId)
                        {
                            m_impl->activeSendTransferId.clear();
                        }
                    }
                    if (ctrl.totalBytes > 0 || ctrl.bytesDone > 0)
                    {
                        uint64_t doneBytes = (std::max)(snap.bytesDone, (std::max)(ctrl.bytesDone, ctrl.totalBytes));
                        uint64_t totalBytes = (std::max)(doneBytes, ctrl.totalBytes > 0 ? ctrl.totalBytes : snap.totalBytes);
                        m_impl->progressTracker.Update(now, doneBytes, totalBytes, snap.totalFiles, snap.totalFiles, true);
                    }
                    m_impl->progressTracker.MarkCompleted(now);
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
                if (!m_impl->activeRemoteDrag.has_value()
                    || m_impl->activeRemoteDrag->dragId == pkt.dragId
                    || pkt.dragId.empty())
                {
                    m_impl->activeRemoteDrag.reset();
                    m_impl->NotifyRemoteDragVisual(false, ClipboardSync::DragFileIconKind::Generic, 0);
                }
            }
            // resume_source / commit_source_cancel 由 SoftKvm::Engine 反向拖拽通道同步消费，此处不改动 activeRemoteDrag 或 dragFileToken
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
            m_impl->NotifyRemoteDragVisual(false, ClipboardSync::DragFileIconKind::Generic, 0);
            if (!m_impl->activeRemoteDrag.has_value()
                || m_impl->activeRemoteDrag->dragId != commit.dragId)
            {
                MiDisplay::AppLogger::Shared().Warn(
                    "[DRAG-SYNC] clip_recv_0x2C_ignored no_matching_active_drag dragId=" + commit.dragId,
                    MiDisplay::LogCategory::App);
                return;
            }
            auto drag = std::move(*m_impl->activeRemoteDrag);
            m_impl->activeRemoteDrag.reset();

            POINT curPt{};
            if (GetCursorPos(&curPt) == FALSE)
            {
                std::wstring fallback = m_impl->defaultPasteDir.empty()
                    ? DefaultPasteDirectoryPath()
                    : m_impl->defaultPasteDir;
                m_impl->TriggerDragDropReceive(drag, Impl::DetectedDropTarget{ DropTargetKind::FallbackDefault, fallback });
                break;
            }
            auto dropTarget = m_impl->DetectDropTargetAtPoint(curPt);
            m_impl->TriggerDragDropReceive(drag, dropTarget);
            break;
        }
        default:
            break;
        }
    }

    void Manager::HandleBulkMessage(
        PeerProtocol::PeerMessageType msgType,
        uint16_t streamId,
        std::vector<uint8_t> const& payload)
    {
        if (m_impl->stopping.load(std::memory_order_acquire)) return;

        // 剪贴板二进制 Blob（0x21..0x23）
        if (msgType == PeerProtocol::PeerMessageType::ClipboardBlobStart)
        {
            std::string_view json(reinterpret_cast<char const*>(payload.data()), payload.size());
            auto meta = ClipboardSync::ParseClipboardBlobStart(json);
            if (!meta) return;
            std::lock_guard<std::mutex> lock(m_impl->bulkMutex);
            m_impl->blobReceiver.Start(streamId, *meta);
            return;
        }
        if (msgType == PeerProtocol::PeerMessageType::ClipboardBlobChunk)
        {
            std::lock_guard<std::mutex> lock(m_impl->bulkMutex);
            m_impl->blobReceiver.AppendChunk(streamId, payload.data(), payload.size());
            return;
        }
        if (msgType == PeerProtocol::PeerMessageType::ClipboardBlobEnd)
        {
            std::string_view json(reinterpret_cast<char const*>(payload.data()), payload.size());
            auto end = ClipboardSync::ParseClipboardBlobEnd(json);
            if (!end) return;
            std::optional<ClipboardSync::ClipboardBlobReceiver::CompletedBlob> completed;
            {
                std::lock_guard<std::mutex> lock(m_impl->bulkMutex);
                completed = m_impl->blobReceiver.Finish(streamId, *end);
            }
            if (completed)
            {
                auto blob = std::make_shared<ClipboardSync::ClipboardBlobReceiver::CompletedBlob>(std::move(*completed));
                m_impl->PostToTray([this, blob]() {
                    if (!m_impl->enabled) return;
                    if (!m_impl->stateMachine.OnRemoteBlob(blob->meta)) return;
                    m_impl->SyncPasteHotkey();
                    if (blob->meta.mime == "text/plain")
                    {
                        std::string_view utf8(reinterpret_cast<char const*>(blob->bytes.data()), blob->bytes.size());
                        m_impl->WriteUnicodeTextToClipboard(Util::Utf8ToWide(utf8), blob->meta.sha256);
                    }
                    else if (blob->meta.mime == "image/png")
                    {
                        m_impl->WritePngToClipboard(blob->bytes, blob->meta.sha256);
                    }
                    m_impl->NotifyUi();
                });
            }
            return;
        }

        // 文件/文件夹流式传输（0x26..0x29）
        if (msgType == PeerProtocol::PeerMessageType::FilePullRequest)
        {
            // 兼容对端经 Bulk 通道发来 0x25 FilePullRequest
            m_impl->PostToTray([this, streamId, payload]() {
                HandleControlMessage(PeerProtocol::PeerMessageType::FilePullRequest, streamId, payload);
            });
            return;
        }

        auto sendCancelToSource = [this](std::string const& transferId, std::string const& reason, uint64_t bytesDone, uint64_t totalBytes) {
            ClipboardSync::FileTransferControlPayload ctrl{ transferId, "cancel", reason, bytesDone, totalBytes };
            if (m_impl->callbacks.sendControlJson)
            {
                m_impl->callbacks.sendControlJson(
                    PeerProtocol::PeerMessageType::FileTransferControl,
                    ClipboardSync::SerializeFileTransferControl(ctrl),
                    0);
            }
        };

        auto failOnTray = [this](std::string transferId, std::string reason) {
            std::string displayErr = (reason == "insufficient_space")
                ? "目标磁盘剩余空间不足（需预留 16 MB）"
                : (reason == "sha256_mismatch" ? "文件 SHA-256 校验失败，已自动清理" : ("接收失败：" + reason));
            m_impl->PostToTray([this, transferId = std::move(transferId), displayErr = std::move(displayErr)]() {
                if (m_impl->progressTracker.Snapshot().transferId == transferId)
                {
                    m_impl->progressTracker.MarkFailed(NowSteadyMs(), displayErr);
                    m_impl->NotifyUi();
                }
            });
        };

        std::lock_guard<std::mutex> lock(m_impl->bulkMutex);
        if (!m_impl->fileReceiver || streamId != m_impl->activeRecvStreamId) return;

        std::string const tid = m_impl->activeRecvTransferId;

        if (msgType == PeerProtocol::PeerMessageType::FileStreamManifest)
        {
            std::string_view json(reinterpret_cast<char const*>(payload.data()), payload.size());
            auto mf = ClipboardSync::ParseFileStreamManifest(json);
            if (!mf) return;
            if (!m_impl->fileReceiver->OnManifest(*mf))
            {
                std::string reason = m_impl->fileReceiver->ErrorReason();
                uint64_t done = m_impl->fileReceiver->BytesDone();
                uint64_t tot = m_impl->fileReceiver->TotalBytes();
                m_impl->AbortReceiverLocked(reason);
                sendCancelToSource(tid, reason, done, tot);
                failOnTray(tid, reason);
                return;
            }
            uint64_t done = m_impl->fileReceiver->BytesDone();
            uint64_t tot = m_impl->fileReceiver->TotalBytes();
            int filesDone = m_impl->fileReceiver->FilesDone();
            int totalFiles = m_impl->fileReceiver->TotalFiles();
            bool mfFinal = m_impl->fileReceiver->ManifestFinal();
            uint64_t now = NowSteadyMs();
            m_impl->PostToTray([this, tid, now, done, tot, filesDone, totalFiles, mfFinal]() {
                if (m_impl->progressTracker.Snapshot().transferId == tid)
                {
                    m_impl->progressTracker.Update(now, done, tot, filesDone, totalFiles, mfFinal);
                    m_impl->NotifyUi();
                }
            });
            return;
        }

        if (msgType == PeerProtocol::PeerMessageType::FileTreeEntry)
        {
            std::string_view json(reinterpret_cast<char const*>(payload.data()), payload.size());
            auto te = ClipboardSync::ParseFileTreeEntry(json);
            if (!te || !m_impl->fileReceiver->OnTreeEntry(*te))
            {
                std::string reason = m_impl->fileReceiver->ErrorReason();
                if (reason.empty()) reason = "invalid_tree_entry";
                uint64_t done = m_impl->fileReceiver->BytesDone();
                uint64_t tot = m_impl->fileReceiver->TotalBytes();
                m_impl->AbortReceiverLocked(reason);
                sendCancelToSource(tid, reason, done, tot);
                failOnTray(tid, reason);
            }
            return;
        }

        if (msgType == PeerProtocol::PeerMessageType::FileChunkData)
        {
            if (!m_impl->fileReceiver->OnChunkData(payload.data(), payload.size()))
            {
                std::string reason = m_impl->fileReceiver->ErrorReason();
                if (reason.empty()) reason = "chunk_write_failed";
                uint64_t done = m_impl->fileReceiver->BytesDone();
                uint64_t tot = m_impl->fileReceiver->TotalBytes();
                m_impl->AbortReceiverLocked(reason);
                sendCancelToSource(tid, reason, done, tot);
                failOnTray(tid, reason);
                return;
            }

            uint64_t now = NowSteadyMs();
            if (now >= m_impl->lastProgressFeedbackMs
                && (now - m_impl->lastProgressFeedbackMs) >= ClipboardSync::kProgressFeedbackIntervalMs)
            {
                m_impl->lastProgressFeedbackMs = now;
                uint64_t done = m_impl->fileReceiver->BytesDone();
                uint64_t tot = m_impl->fileReceiver->TotalBytes();
                int filesDone = m_impl->fileReceiver->FilesDone();
                int totalFiles = m_impl->fileReceiver->TotalFiles();
                bool mfFinal = m_impl->fileReceiver->ManifestFinal();

                ClipboardSync::FileTransferControlPayload prog{ tid, "progress", "", done, tot };
                if (m_impl->callbacks.sendControlJson)
                {
                    m_impl->callbacks.sendControlJson(
                        PeerProtocol::PeerMessageType::FileTransferControl,
                        ClipboardSync::SerializeFileTransferControl(prog),
                        0);
                }

                m_impl->PostToTray([this, tid, now, done, tot, filesDone, totalFiles, mfFinal]() {
                    if (m_impl->progressTracker.Snapshot().transferId == tid)
                    {
                        m_impl->progressTracker.Update(now, done, tot, filesDone, totalFiles, mfFinal);
                        m_impl->NotifyUi();
                    }
                });
            }
            return;
        }

        if (msgType == PeerProtocol::PeerMessageType::FileStreamEnd)
        {
            std::string_view json(reinterpret_cast<char const*>(payload.data()), payload.size());
            auto se = ClipboardSync::ParseFileStreamEnd(json);
            if (!se || !m_impl->fileReceiver->OnStreamEnd(*se))
            {
                std::string reason = m_impl->fileReceiver->ErrorReason();
                if (reason.empty()) reason = "stream_end_failed";
                uint64_t done = m_impl->fileReceiver->BytesDone();
                uint64_t tot = m_impl->fileReceiver->TotalBytes();
                m_impl->AbortReceiverLocked(reason);
                sendCancelToSource(tid, reason, done, tot);
                failOnTray(tid, reason);
                return;
            }

            if (se->scope == "transfer" && m_impl->fileReceiver->IsCompleted())
            {
                uint64_t done = m_impl->fileReceiver->BytesDone();
                uint64_t tot = (std::max)(m_impl->fileReceiver->TotalBytes(), done);
                int filesDone = m_impl->fileReceiver->FilesDone();
                auto finalized = m_impl->fileReceiver->FinalizedPaths();
                auto targetKind = m_impl->activeRecvTargetKind;
                bool const isDragDrop = m_impl->activeRecvIsDragDrop;
                bool const isFallbackDefault = m_impl->activeRecvFallbackDefault;
                m_impl->fileReceiver.reset();
                m_impl->activeRecvStreamId = 0;
                m_impl->activeRecvTransferId.clear();
                m_impl->activeRecvIsDragDrop = false;
                m_impl->activeRecvFallbackDefault = false;

                ClipboardSync::FileTransferControlPayload ack{ tid, "complete_ack", "", done, tot };
                if (m_impl->callbacks.sendControlJson)
                {
                    m_impl->callbacks.sendControlJson(
                        PeerProtocol::PeerMessageType::FileTransferControl,
                        ClipboardSync::SerializeFileTransferControl(ack),
                        0);
                }

                std::string firstPathUtf8 = finalized.empty() ? std::string{} : ClipboardSync::FsPathToUtf8(finalized.front());
                m_impl->PostToTray([this, tid, done, tot, filesDone, targetKind, isDragDrop, isFallbackDefault, finalized = std::move(finalized), firstPathUtf8 = std::move(firstPathUtf8)]() {
                    uint64_t now = NowSteadyMs();
                    bool under250 = false;
                    if (m_impl->progressTracker.Snapshot().transferId == tid)
                    {
                        m_impl->progressTracker.Update(now, done, tot, filesDone, filesDone, true);
                        under250 = m_impl->progressTracker.MarkCompleted(now, firstPathUtf8);
                        m_impl->completedFallbackDefaultNotice = isDragDrop && isFallbackDefault;
                    }

                    // < 250ms 小文件直贴聊天/任意应用（仅常规 Ctrl+V 粘贴触发；跨设备拖拽落盘绝不篡改系统剪贴板）
                    if (!isDragDrop && targetKind == ClipboardSync::PasteTargetKind::OtherApp && under250 && !finalized.empty())
                    {
                        if (m_impl->WriteFilesHdropToClipboard(finalized))
                        {
                            m_impl->hotkeySuspendUntilMs = now + 180;
                            m_impl->SyncPasteHotkey();
                            InjectSyntheticCtrlV();
                        }
                    }
                    m_impl->NotifyUi();
                });
            }
            return;
        }
    }

    void Manager::TriggerPasteToDefaultFolder()
    {
        m_impl->TriggerPaste(/*forceDefaultDir=*/true);
    }

    void Manager::DismissPendingRemoteIndex()
    {
        m_impl->stateMachine.DisarmRemoteIndex();
        m_impl->SyncPasteHotkey();
        m_impl->NotifyUi();
    }

    void Manager::CancelActiveTransfer()
    {
        m_impl->sendStreamEndSentAtMs = 0;
        auto snap = m_impl->progressTracker.Snapshot();
        if (snap.phase != ClipboardSync::TransferPhase::Running)
        {
            m_impl->progressTracker.Reset();
            m_impl->NotifyUi();
            return;
        }

        if (m_impl->callbacks.sendControlJson && !snap.transferId.empty())
        {
            ClipboardSync::FileTransferControlPayload ctrl{
                snap.transferId, "cancel", "user_cancelled", snap.bytesDone, snap.totalBytes
            };
            m_impl->callbacks.sendControlJson(
                PeerProtocol::PeerMessageType::FileTransferControl,
                ClipboardSync::SerializeFileTransferControl(ctrl),
                0);
        }

        if (snap.direction == ClipboardSync::TransferDirection::Sending)
        {
            m_impl->sendCancelFlag.store(true, std::memory_order_release);
        }
        else if (snap.direction == ClipboardSync::TransferDirection::Receiving)
        {
            std::lock_guard<std::mutex> lock(m_impl->bulkMutex);
            m_impl->AbortReceiverLocked("user_cancelled");
        }

        m_impl->progressTracker.MarkCancelled(NowSteadyMs());
        m_impl->NotifyUi();
    }

    void Manager::DismissTransferCapsule()
    {
        if (m_impl->progressTracker.DismissTerminalCapsule())
        {
            m_impl->completedFallbackDefaultNotice = false;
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
        out.transfer = m_impl->progressTracker.Snapshot();
        out.transferFallbackDefaultNotice = (out.transfer.phase == ClipboardSync::TransferPhase::Completed)
            && m_impl->completedFallbackDefaultNotice;
        return out;
    }
} // namespace ClipboardAndFileSync

#else // Non-Windows host stub

namespace ClipboardAndFileSync
{
    struct Manager::Impl {};
    Manager::Manager() : m_impl(std::make_unique<Impl>()) {}
    Manager::~Manager() = default;
    void Manager::Stop() {}
    void Manager::SetEnabled(bool) {}
    void Manager::SetDefaultPasteDirectory(std::wstring) {}
    void Manager::SetPeerConnectionState(bool, bool, std::string) {}
    void Manager::AuthorizeDragToken(std::string const&, std::string const&, std::vector<std::filesystem::path> const&) {}
    void Manager::RevokeDragToken(std::string const&) {}
    void Manager::ClearRemoteDragSession() {}
    void Manager::TriggerReverseDragDropReceive(ClipboardSync::DragSessionSyncPayload const&, int, int) {}
    void Manager::HandleClipboardUpdate() {}
    bool Manager::HandleHotkey(int) { return false; }
    void Manager::Tick() {}
    void Manager::HandleControlMessage(PeerProtocol::PeerMessageType, uint16_t, std::vector<uint8_t> const&) {}
    void Manager::HandleBulkMessage(PeerProtocol::PeerMessageType, uint16_t, std::vector<uint8_t> const&) {}
    void Manager::TriggerPasteToDefaultFolder() {}
    void Manager::DismissPendingRemoteIndex() {}
    void Manager::CancelActiveTransfer() {}
    void Manager::DismissTransferCapsule() {}
    UiSnapshot Manager::GetUiSnapshot() const { return {}; }
    void OpenFolderAndSelectPath(std::wstring const&, std::wstring const&) {}
    std::optional<std::wstring> PickFolderDialog(void*, std::wstring const&) { return std::nullopt; }
    std::wstring DefaultPasteDirectoryPath() { return {}; }
} // namespace ClipboardAndFileSync

#endif
