#include "WinDragSessionMonitor.h"

#ifdef _WIN32

#include <windows.h>
#include <objbase.h>
#include <ole2.h>
#include <oleauto.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <shlguid.h>
#include <exdisp.h>
#include <servprov.h>
#include <wrl/client.h>

#include "AppLogger.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cwchar>
#include <deque>
#include <mutex>
#include <thread>

#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "oleaut32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "uuid.lib")

using Microsoft::WRL::ComPtr;

namespace SoftKvm
{
    namespace
    {
        constexpr wchar_t kProbeWindowClass[] = L"MiDisplayOleDragProbeWindow";
        constexpr wchar_t kInertGuardWindowClass[] = L"MiDisplayDragCancelGuardWindow";

        uint64_t SteadyNowMs() noexcept
        {
            using namespace std::chrono;
            return static_cast<uint64_t>(
                duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count());
        }

        LRESULT CALLBACK SilentOverlayWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
        {
            switch (msg)
            {
            case WM_MOUSEACTIVATE:
                return MA_NOACTIVATE;
            case WM_ERASEBKGND:
                return 1;
            default:
                return DefWindowProcW(hwnd, msg, wParam, lParam);
            }
        }

        bool EnsureSilentWindowClass(wchar_t const* className) noexcept
        {
            HINSTANCE inst = GetModuleHandleW(nullptr);
            WNDCLASSEXW existing{};
            existing.cbSize = sizeof(existing);
            if (GetClassInfoExW(inst, className, &existing) != FALSE)
            {
                return true;
            }
            WNDCLASSEXW wc{};
            wc.cbSize = sizeof(wc);
            wc.lpfnWndProc = &SilentOverlayWndProc;
            wc.hInstance = inst;
            wc.lpszClassName = className;
            return RegisterClassExW(&wc) != 0 || GetLastError() == ERROR_CLASS_ALREADY_EXISTS;
        }

        bool WindowHasClassName(HWND hwnd, wchar_t const* expected) noexcept
        {
            if (!hwnd || !expected) return false;
            wchar_t cls[96]{};
            if (GetClassNameW(hwnd, cls, static_cast<int>(std::size(cls))) <= 0)
            {
                return false;
            }
            return std::wcscmp(cls, expected) == 0;
        }

        bool IsOleDragCaptureWindow(HWND hwnd) noexcept
        {
            return WindowHasClassName(hwnd, L"CLIPBRDWNDCLASS");
        }

        bool IsExplorerRootWindow(HWND hwnd) noexcept
        {
            return WindowHasClassName(hwnd, L"CabinetWClass")
                || WindowHasClassName(hwnd, L"ExploreWClass");
        }

        bool IsDesktopRootWindow(HWND hwnd) noexcept
        {
            if (!hwnd) return false;
            if (WindowHasClassName(hwnd, L"Progman"))
            {
                return true;
            }
            if (WindowHasClassName(hwnd, L"WorkerW"))
            {
                return FindWindowExW(hwnd, nullptr, L"SHELLDLL_DefView", nullptr) != nullptr;
            }
            return false;
        }

        bool IsInsideDesktopShellView(HWND hitHwnd, HWND rootHwnd) noexcept
        {
            if (IsDesktopRootWindow(rootHwnd))
            {
                return true;
            }
            HWND cur = hitHwnd;
            for (int depth = 0; cur && depth < 12; ++depth)
            {
                if (WindowHasClassName(cur, L"SHELLDLL_DefView"))
                {
                    HWND parent = GetParent(cur);
                    if (parent && (WindowHasClassName(parent, L"Progman") || WindowHasClassName(parent, L"WorkerW")))
                    {
                        return true;
                    }
                }
                cur = GetParent(cur);
            }
            return false;
        }

        HWND FindShellTabAncestor(HWND hitHwnd, HWND rootHwnd) noexcept
        {
            HWND cur = hitHwnd;
            for (int depth = 0; cur && cur != rootHwnd && depth < 16; ++depth)
            {
                if (WindowHasClassName(cur, L"ShellTabWindowClass"))
                {
                    return cur;
                }
                cur = GetParent(cur);
            }
            return rootHwnd ? FindWindowExW(rootHwnd, nullptr, L"ShellTabWindowClass", nullptr) : nullptr;
        }

        // 校验起始点是否位于 Explorer 文件列表视图（SHELLDLL_DefView 及其后代 DirectUIHWND / SysListView32），
        // 避免在地址栏、搜索框或导航栏拖选文本时误取文件列表选中项
        bool IsInsideExplorerFileView(HWND hitHwnd, HWND rootHwnd) noexcept
        {
            HWND cur = hitHwnd;
            for (int depth = 0; cur && cur != rootHwnd && depth < 16; ++depth)
            {
                if (WindowHasClassName(cur, L"SHELLDLL_DefView"))
                {
                    return true;
                }
                cur = GetParent(cur);
            }
            return false;
        }

        bool QueryCurrentProcessElevated() noexcept
        {
            HANDLE token = nullptr;
            if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token) == FALSE || !token)
            {
                return false;
            }
            TOKEN_ELEVATION elevation{};
            DWORD retLen = 0;
            bool const ok = (GetTokenInformation(token, TokenElevation, &elevation, sizeof(elevation), &retLen) != FALSE);
            CloseHandle(token);
            return ok && elevation.TokenIsElevated != 0;
        }

        std::vector<std::filesystem::path> ExtractHdropPathsFromDataObject(IDataObject* dataObj)
        {
            std::vector<std::filesystem::path> out;
            if (!dataObj) return out;

            FORMATETC fmt{};
            fmt.cfFormat = CF_HDROP;
            fmt.ptd = nullptr;
            fmt.dwAspect = DVASPECT_CONTENT;
            fmt.lindex = -1;
            fmt.tymed = TYMED_HGLOBAL;

            STGMEDIUM stg{};
            if (FAILED(dataObj->GetData(&fmt, &stg)))
            {
                return out;
            }

            if (stg.tymed == TYMED_HGLOBAL && stg.hGlobal != nullptr)
            {
                // DragQueryFileW 直接接收 HDROP (HGLOBAL 句柄)，绝不对其传入 GlobalLock 返回指针
                HDROP hDrop = static_cast<HDROP>(stg.hGlobal);
                UINT count = DragQueryFileW(hDrop, 0xFFFFFFFFu, nullptr, 0);
                out.reserve(count);
                for (UINT i = 0; i < count; ++i)
                {
                    UINT len = DragQueryFileW(hDrop, i, nullptr, 0);
                    if (len == 0) continue;
                    std::wstring buf(len + 1, L'\0');
                    if (DragQueryFileW(hDrop, i, buf.data(), len + 1) > 0)
                    {
                        buf.resize(len);
                        out.emplace_back(std::move(buf));
                    }
                }
            }
            ReleaseStgMedium(&stg);
            return out;
        }

        // 检查起始窗口线程与当前前台线程是否存在 ole32!DoDragDrop 独占捕获窗 CLIPBRDWNDCLASS
        HWND QueryActiveOleCaptureHwndOnce(POINT startPt) noexcept
        {
            HWND srcHwnd = WindowFromPoint(startPt);
            if (srcHwnd)
            {
                DWORD srcTid = GetWindowThreadProcessId(srcHwnd, nullptr);
                if (srcTid != 0)
                {
                    GUITHREADINFO gti{};
                    gti.cbSize = sizeof(gti);
                    if (GetGUIThreadInfo(srcTid, &gti) != FALSE && IsOleDragCaptureWindow(gti.hwndCapture))
                    {
                        return gti.hwndCapture;
                    }
                }
            }

            GUITHREADINFO fgInfo{};
            fgInfo.cbSize = sizeof(fgInfo);
            if (GetGUIThreadInfo(0, &fgInfo) != FALSE && IsOleDragCaptureWindow(fgInfo.hwndCapture))
            {
                return fgInfo.hwndCapture;
            }
            return nullptr;
        }

        // 层 1 快路径（<4ms）：通过 IShellWindows 读取 Explorer（含 Win11 多标签）或桌面选中项 CF_HDROP
        std::vector<std::filesystem::path> ProbeShellWindowsFastPath(POINT startPt)
        {
            HWND hitHwnd = WindowFromPoint(startPt);
            HWND rootHwnd = hitHwnd ? GetAncestor(hitHwnd, GA_ROOT) : nullptr;
            bool const isExplorer = IsExplorerRootWindow(rootHwnd);
            bool const isDesktop = !isExplorer && IsInsideDesktopShellView(hitHwnd, rootHwnd);
            if (!isExplorer && !isDesktop)
            {
                return {};
            }

            ComPtr<IShellWindows> shellWindows;
            if (FAILED(CoCreateInstance(CLSID_ShellWindows, nullptr, CLSCTX_ALL, IID_PPV_ARGS(&shellWindows)))
                || !shellWindows)
            {
                return {};
            }

            if (isDesktop)
            {
                VARIANT vEmpty{};
                VariantInit(&vEmpty);
                long hwndDesktop = 0;
                ComPtr<IDispatch> disp;
                HRESULT hr = shellWindows->FindWindowSW(
                    &vEmpty,
                    &vEmpty,
                    SWC_DESKTOP,
                    &hwndDesktop,
                    SWFO_NEEDDISPATCH,
                    &disp);
                VariantClear(&vEmpty);
                if (FAILED(hr) || !disp)
                {
                    return {};
                }

                ComPtr<IServiceProvider> sp;
                if (FAILED(disp.As(&sp)) || !sp) return {};

                ComPtr<IShellBrowser> browser;
                if (FAILED(sp->QueryService(SID_STopLevelBrowser, IID_PPV_ARGS(&browser))) || !browser) return {};

                ComPtr<IShellView> shellView;
                if (FAILED(browser->QueryActiveShellView(&shellView)) || !shellView) return {};

                ComPtr<IDataObject> dataObj;
                if (FAILED(shellView->GetItemObject(SVGIO_SELECTION, IID_PPV_ARGS(&dataObj))) || !dataObj) return {};

                return ExtractHdropPathsFromDataObject(dataObj.Get());
            }

            // Explorer（含 Windows 11 多标签页）：仅当起拖点位于文件视图区（SHELLDLL_DefView 后代）才走 Layer 1 快路径
            if (!IsInsideExplorerFileView(hitHwnd, rootHwnd))
            {
                return {};
            }

            HWND targetTabHwnd = FindShellTabAncestor(hitHwnd, rootHwnd);
            long count = 0;
            if (FAILED(shellWindows->get_Count(&count)) || count <= 0)
            {
                return {};
            }

            std::vector<std::filesystem::path> fallbackPaths;
            for (long i = 0; i < count; ++i)
            {
                VARIANT vIdx{};
                VariantInit(&vIdx);
                vIdx.vt = VT_I4;
                vIdx.lVal = i;

                ComPtr<IDispatch> disp;
                HRESULT hr = shellWindows->Item(vIdx, &disp);
                VariantClear(&vIdx);
                if (FAILED(hr) || !disp) continue;

                ComPtr<IWebBrowserApp> webApp;
                if (FAILED(disp.As(&webApp)) || !webApp) continue;

                SHANDLE_PTR rawHwnd = 0;
                if (FAILED(webApp->get_HWND(&rawHwnd))) continue;
                if (reinterpret_cast<HWND>(rawHwnd) != rootHwnd) continue;

                ComPtr<IServiceProvider> sp;
                if (FAILED(webApp.As(&sp)) || !sp) continue;

                ComPtr<IShellBrowser> browser;
                if (FAILED(sp->QueryService(SID_STopLevelBrowser, IID_PPV_ARGS(&browser))) || !browser) continue;

                HWND browserHwnd = nullptr;
                browser->GetWindow(&browserHwnd);
                bool const matchesTab = (targetTabHwnd != nullptr && browserHwnd == targetTabHwnd);

                ComPtr<IShellView> shellView;
                if (FAILED(browser->QueryActiveShellView(&shellView)) || !shellView)
                {
                    if (matchesTab)
                    {
                        return {};
                    }
                    continue;
                }

                ComPtr<IDataObject> dataObj;
                if (FAILED(shellView->GetItemObject(SVGIO_SELECTION, IID_PPV_ARGS(&dataObj))) || !dataObj)
                {
                    if (matchesTab)
                    {
                        // 精确命中活动标签页但无选中项：立即返回空落入层 2 探针，绝不 continue 误读后台标签页
                        return {};
                    }
                    continue;
                }

                auto paths = ExtractHdropPathsFromDataObject(dataObj.Get());
                if (!paths.empty())
                {
                    if (matchesTab || targetTabHwnd == nullptr)
                    {
                        return paths;
                    }
                    if (fallbackPaths.empty())
                    {
                        fallbackPaths = std::move(paths);
                    }
                }
                else if (matchesTab)
                {
                    // 精确命中活动标签页但无选中项（如导航树起拖）：立即返回空以干净落入层 2 探针，绝不误读非活动标签页
                    return {};
                }
            }
            return fallbackPaths;
        }

        // 层 2 通用兜底标准 COM IDropTarget（零注入、零杀软告警）
        struct ProbeCaptureState
        {
            bool entered{ false };
            std::vector<std::filesystem::path> paths;
        };

        class ComDragProbeDropTarget final : public IDropTarget
        {
        public:
            explicit ComDragProbeDropTarget(std::shared_ptr<ProbeCaptureState> state)
                : m_state(std::move(state))
            {
            }

            HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppvObject) override
            {
                if (!ppvObject) return E_POINTER;
                if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, IID_IDropTarget))
                {
                    *ppvObject = static_cast<IDropTarget*>(this);
                    AddRef();
                    return S_OK;
                }
                *ppvObject = nullptr;
                return E_NOINTERFACE;
            }

            ULONG STDMETHODCALLTYPE AddRef() override
            {
                return m_refCount.fetch_add(1, std::memory_order_relaxed) + 1;
            }

            ULONG STDMETHODCALLTYPE Release() override
            {
                ULONG count = m_refCount.fetch_sub(1, std::memory_order_acq_rel) - 1;
                if (count == 0)
                {
                    delete this;
                }
                return count;
            }

            HRESULT STDMETHODCALLTYPE DragEnter(
                IDataObject* pDataObj,
                DWORD /*grfKeyState*/,
                POINTL /*pt*/,
                DWORD* pdwEffect) override
            {
                if (pdwEffect)
                {
                    *pdwEffect = DROPEFFECT_COPY; // 防禁入图标闪烁
                }
                if (m_state && !m_state->entered)
                {
                    m_state->paths = ExtractHdropPathsFromDataObject(pDataObj);
                    m_state->entered = true;
                }
                return S_OK;
            }

            HRESULT STDMETHODCALLTYPE DragOver(
                DWORD /*grfKeyState*/,
                POINTL /*pt*/,
                DWORD* pdwEffect) override
            {
                if (pdwEffect)
                {
                    *pdwEffect = DROPEFFECT_COPY;
                }
                return S_OK;
            }

            HRESULT STDMETHODCALLTYPE DragLeave() override
            {
                return S_OK;
            }

            HRESULT STDMETHODCALLTYPE Drop(
                IDataObject* /*pDataObj*/,
                DWORD /*grfKeyState*/,
                POINTL /*pt*/,
                DWORD* pdwEffect) override
            {
                if (pdwEffect)
                {
                    *pdwEffect = DROPEFFECT_NONE;
                }
                return S_OK;
            }

        private:
            ~ComDragProbeDropTarget() = default;
            std::atomic<ULONG> m_refCount{ 1 };
            std::shared_ptr<ProbeCaptureState> m_state;
        };

        void PumpPendingStaMessages() noexcept
        {
            MSG msg{};
            while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE) != FALSE)
            {
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
        }
    } // namespace

    struct WinDragSessionMonitor::Impl
    {
        struct ProbeRequest
        {
            uint64_t gestureId{ 0 };
            int startX{ 0 };
            int startY{ 0 };
            int curX{ 0 };
            int curY{ 0 };
            bool isRemote{ false };
            uint32_t probeAttempt{ 1 };
        };

        struct SafeCancelRequest
        {
            uintptr_t captureHwndValue{ 0 };
            int parkedX{ 0 };
            int parkedY{ 0 };
            bool injectSyntheticLeftUp{ true };
        };

        ProbeCompletedCallback onProbeCompleted;
        InjectSyntheticLeftUpCallback onInjectSyntheticLeftUp;

        std::mutex queueMutex; // 严格叶子锁：仅拷贝 POD 请求，绝不在持锁时调用 COM/Win32 IO
        std::optional<ProbeRequest> pendingProbe;
        std::deque<SafeCancelRequest> pendingCancels;
        uint64_t lastSubmittedGestureId{ 0 };
        uint32_t lastSubmittedAttempt{ 0 };

        std::atomic<uint64_t> activeGestureId{ 0 };
        std::atomic<bool> stopping{ false };
        HANDLE wakeEvent{ nullptr };
        std::thread staThread;

        void PumpWaitMs(uint32_t waitMs, std::function<bool()> const& earlyStop) noexcept
        {
            uint64_t const deadline = SteadyNowMs() + waitMs;
            for (;;)
            {
                PumpPendingStaMessages();
                if (stopping.load(std::memory_order_acquire) || (earlyStop && earlyStop()))
                {
                    break;
                }
                uint64_t const now = SteadyNowMs();
                if (now >= deadline)
                {
                    break;
                }
                DWORD rem = static_cast<DWORD>(deadline - now);
                DWORD waitRes = MsgWaitForMultipleObjects(
                    wakeEvent ? 1u : 0u,
                    wakeEvent ? &wakeEvent : nullptr,
                    FALSE,
                    rem,
                    QS_ALLINPUT);
                if (waitRes == WAIT_OBJECT_0 && wakeEvent)
                {
                    ResetEvent(wakeEvent);
                }
            }
            PumpPendingStaMessages();
        }

        // 层 2 通用兜底：光标下短暂置顶 24×24px alpha=1/255 官方 COM RegisterDragDrop 探针窗 + (+1,0)/(-1,0) 往返微移
        std::vector<std::filesystem::path> ProbeViaComDropTarget(
            uint64_t gestureId,
            uint64_t deadlineMs,
            bool& outEntered,
            uint64_t& outElapsedMs)
        {
            outEntered = false;
            outElapsedMs = 0;
            uint64_t const layer2StartMs = SteadyNowMs();

            if (!EnsureSilentWindowClass(kProbeWindowClass))
            {
                return {};
            }

            POINT cur{};
            if (GetCursorPos(&cur) == FALSE)
            {
                return {};
            }

            constexpr int kProbeWinSize = 24;
            constexpr int kProbeHalf = kProbeWinSize / 2;

            HINSTANCE inst = GetModuleHandleW(nullptr);
            DWORD const exStyle = WS_EX_LAYERED | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TOPMOST;
            HWND probeHwnd = CreateWindowExW(
                exStyle,
                kProbeWindowClass,
                L"",
                WS_POPUP,
                cur.x - kProbeHalf,
                cur.y - kProbeHalf,
                kProbeWinSize,
                kProbeWinSize,
                nullptr,
                nullptr,
                inst,
                nullptr);
            if (!probeHwnd)
            {
                return {};
            }

            SetLayeredWindowAttributes(probeHwnd, 0, 1, LWA_ALPHA);

            auto captureState = std::make_shared<ProbeCaptureState>();
            ComPtr<IDropTarget> dropTarget;
            dropTarget.Attach(new ComDragProbeDropTarget(captureState));

            bool registered = false;
            auto cleanup = [&]() noexcept {
                ShowWindow(probeHwnd, SW_HIDE);
                if (registered)
                {
                    RevokeDragDrop(probeHwnd);
                    registered = false;
                }
                DestroyWindow(probeHwnd);
                PumpPendingStaMessages();
            };

            if (FAILED(RegisterDragDrop(probeHwnd, dropTarget.Get())))
            {
                cleanup();
                outElapsedMs = SteadyNowMs() - layer2StartMs;
                return {};
            }
            registered = true;

            SetWindowPos(
                probeHwnd,
                HWND_TOPMOST,
                cur.x - kProbeHalf,
                cur.y - kProbeHalf,
                kProbeWinSize,
                kProbeWinSize,
                SWP_NOACTIVATE | SWP_SHOWWINDOW);

            // 注入 (+1, 0) + (-1, 0) 往返微移，切实驱动 ole32!CDragOperation::UpdateTarget 命中探针窗并回调 DragEnter
            INPUT nudges[2]{};
            nudges[0].type = INPUT_MOUSE;
            nudges[0].mi.dx = 1;
            nudges[0].mi.dy = 0;
            nudges[0].mi.dwFlags = MOUSEEVENTF_MOVE;
            nudges[0].mi.dwExtraInfo = static_cast<ULONG_PTR>(kSelfInjectedExtraInfo);
            nudges[1].type = INPUT_MOUSE;
            nudges[1].mi.dx = -1;
            nudges[1].mi.dy = 0;
            nudges[1].mi.dwFlags = MOUSEEVENTF_MOVE;
            nudges[1].mi.dwExtraInfo = static_cast<ULONG_PTR>(kSelfInjectedExtraInfo);
            SendInput(2, nudges, sizeof(INPUT));

            uint64_t const now = SteadyNowMs();
            if (now < deadlineMs)
            {
                PumpWaitMs(static_cast<uint32_t>(deadlineMs - now), [&]() noexcept {
                    return captureState->entered
                        || activeGestureId.load(std::memory_order_acquire) != gestureId;
                });
            }

            outEntered = captureState->entered;
            outElapsedMs = SteadyNowMs() - layer2StartMs;
            std::vector<std::filesystem::path> paths = std::move(captureState->paths);
            cleanup();
            return paths;
        }

        void ExecuteProbeOnStaThread(ProbeRequest const& req)
        {
            if (req.gestureId == 0 || activeGestureId.load(std::memory_order_acquire) != req.gestureId)
            {
                return;
            }

            uint64_t const startMs = SteadyNowMs();
            uint64_t const deadlineMs = startMs + kDragProbeTimeoutMs;
            POINT const startPt{ req.startX, req.startY };
            bool const elevated = QueryCurrentProcessElevated();
            char const* const srcLabel = req.isRemote ? "remote" : "local";

            // 步骤 1：零误判起拖确认 —— 校验 CLIPBRDWNDCLASS（最多 12×5ms = 60ms 等待应用进入 DoDragDrop）
            HWND captureHwnd = QueryActiveOleCaptureHwndOnce(startPt);
            for (int attempt = 0; !captureHwnd && attempt < 12; ++attempt)
            {
                if (stopping.load(std::memory_order_acquire)
                    || activeGestureId.load(std::memory_order_acquire) != req.gestureId
                    || !IsPrimaryLogicalMouseButtonDown())
                {
                    return;
                }
                PumpWaitMs(5, [&]() noexcept {
                    return activeGestureId.load(std::memory_order_acquire) != req.gestureId;
                });
                captureHwnd = QueryActiveOleCaptureHwndOnce(startPt);
            }

            if (activeGestureId.load(std::memory_order_acquire) != req.gestureId)
            {
                return;
            }

            if (!captureHwnd)
            {
                // 尚未检测到 OLE 捕获（可能未进入 DoDragDrop，或是框选/标题栏拖动）-> 标记 oleCaptureConfirmed=false 允许受控重试
                LocalDragCandidateIndex emptyRes{};
                emptyRes.gestureId = req.gestureId;
                emptyRes.probeCompleted = true;
                emptyRes.oleCaptureConfirmed = false;
                emptyRes.valid = false;
                uint64_t const elapsedMs = SteadyNowMs() - startMs;
                MiDisplay::AppLogger::Shared().Info(
                    "[DRAG-PROBE] gesture=" + std::to_string(req.gestureId)
                    + " source=" + srcLabel
                    + " attempt=" + std::to_string(req.probeAttempt)
                    + " oleCapture=0 layer1=0 layer2=0 elapsedMs=" + std::to_string(elapsedMs)
                    + " elevated=" + (elevated ? "1" : "0"),
                    MiDisplay::LogCategory::Input);
                if (onProbeCompleted)
                {
                    onProbeCompleted(emptyRes);
                }
                return;
            }

            // 步骤 2：层 1 快路径（Explorer 含 Win11 多标签 / 桌面 < 4ms）
            std::vector<std::filesystem::path> paths = ProbeShellWindowsFastPath(startPt);
            size_t const layer1Count = paths.size();
            size_t layer2Count = 0;
            bool layer2Used = false;
            bool layer2Entered = false;
            uint64_t layer2ElapsedMs = 0;

            // 步骤 3：层 2 通用兜底（第三方文件管理器 / Everything / 微信等，官方 COM RegisterDragDrop）
            if (paths.empty()
                && !stopping.load(std::memory_order_acquire)
                && activeGestureId.load(std::memory_order_acquire) == req.gestureId
                && SteadyNowMs() < deadlineMs)
            {
                layer2Used = true;
                paths = ProbeViaComDropTarget(req.gestureId, deadlineMs, layer2Entered, layer2ElapsedMs);
                layer2Count = paths.size();
            }

            if (activeGestureId.load(std::memory_order_acquire) != req.gestureId)
            {
                return;
            }

            LocalDragCandidateIndex candidate = BuildDragCandidateIndexFromPaths(
                req.gestureId,
                paths,
                reinterpret_cast<uintptr_t>(captureHwnd),
                /*oleCaptureConfirmedOpt=*/true);

            uint64_t const elapsedMs = SteadyNowMs() - startMs;
            std::string logLine = "[DRAG-PROBE] gesture=" + std::to_string(req.gestureId)
                + " source=" + srcLabel
                + " attempt=" + std::to_string(req.probeAttempt)
                + " oleCapture=1 layer1=" + std::to_string(layer1Count)
                + " layer2=" + std::to_string(layer2Count)
                + " layer2Entered=" + (layer2Entered ? "1" : "0")
                + " icon=" + ClipboardSync::DragFileIconKindToString(candidate.iconKind)
                + " valid=" + (candidate.valid ? "1" : "0")
                + " elapsedMs=" + std::to_string(elapsedMs)
                + " elevated=" + (elevated ? "1" : "0");
            if (layer2Used && !layer2Entered)
            {
                logLine += " layer2ElapsedMs=" + std::to_string(layer2ElapsedMs) + " note=uipi_or_non_drop_target";
                MiDisplay::AppLogger::Shared().Warn(logLine, MiDisplay::LogCategory::Input);
            }
            else
            {
                MiDisplay::AppLogger::Shared().Info(logLine, MiDisplay::LogCategory::Input);
            }

            if (onProbeCompleted)
            {
                onProbeCompleted(candidate);
            }
        }

        void ExecuteSafeSourceCancelOnStaThread(SafeCancelRequest const& req)
        {
            // 1. 在当前停泊点下方先垫 2×2px 无 IDropTarget 惰性护栏窗（彻底防左键抬起落盘到桌面或文件夹）
            HWND guardHwnd = nullptr;
            if (EnsureSilentWindowClass(kInertGuardWindowClass))
            {
                HINSTANCE inst = GetModuleHandleW(nullptr);
                DWORD const exStyle = WS_EX_LAYERED | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TOPMOST;
                guardHwnd = CreateWindowExW(
                    exStyle,
                    kInertGuardWindowClass,
                    L"",
                    WS_POPUP,
                    req.parkedX - 1,
                    req.parkedY - 1,
                    2,
                    2,
                    nullptr,
                    nullptr,
                    inst,
                    nullptr);
                if (guardHwnd)
                {
                    SetLayeredWindowAttributes(guardHwnd, 0, 1, LWA_ALPHA);
                    SetWindowPos(
                        guardHwnd,
                        HWND_TOPMOST,
                        req.parkedX - 1,
                        req.parkedY - 1,
                        2,
                        2,
                        SWP_NOACTIVATE | SWP_SHOWWINDOW);
                }
            }

            // 2. 向 CLIPBRDWNDCLASS 直接投递 WM_KEYDOWN(VK_ESCAPE) + WM_CANCELMODE（完全绕过 win32k 全局热键表，
            //    100% 不弹 Ctrl+Esc 开始菜单、不触发 Alt+Esc 切窗）
            HWND captureHwnd = reinterpret_cast<HWND>(req.captureHwndValue);
            if (!captureHwnd || IsWindow(captureHwnd) == FALSE)
            {
                POINT pt{ req.parkedX, req.parkedY };
                captureHwnd = QueryActiveOleCaptureHwndOnce(pt);
            }
            if (captureHwnd && IsWindow(captureHwnd) != FALSE)
            {
                PostMessageW(captureHwnd, WM_KEYDOWN, VK_ESCAPE, static_cast<LPARAM>(0x00010001));
                PostMessageW(captureHwnd, WM_CANCELMODE, 0, 0);
            }
            MiDisplay::AppLogger::Shared().Info(
                "[DRAG-CANCEL] safe_source_cancel captureHwnd="
                + std::to_string(reinterpret_cast<uintptr_t>(captureHwnd))
                + " parked=(" + std::to_string(req.parkedX) + "," + std::to_string(req.parkedY) + ")"
                + " guard=" + (guardHwnd ? "1" : "0"),
                MiDisplay::LogCategory::Input);

            // 短暂泵消息，确保 DoDragDrop 优先消费 VK_ESCAPE/WM_CANCELMODE
            PumpWaitMs(4, nullptr);

            // 3. 按需经 injectThread 注入带 kSelfInjectedExtraInfo 的 MOUSEEVENTF_LEFTUP 干净收尾按键状态
            //    （若已在新 ControlledByPeer 会话前同步排入左键抬起，则跳过延迟注入防止污染新会话）
            if (req.injectSyntheticLeftUp && onInjectSyntheticLeftUp)
            {
                onInjectSyntheticLeftUp();
            }

            // 4. 维持惰性护栏窗 20ms 后立即销毁
            PumpWaitMs(kSafeCancelGuardHoldMs, nullptr);

            if (guardHwnd)
            {
                ShowWindow(guardHwnd, SW_HIDE);
                DestroyWindow(guardHwnd);
                PumpPendingStaMessages();
            }
        }

        void StaThreadMain()
        {
            // OleInitialize(nullptr) 内部执行 COINIT_APARTMENTTHREADED (STA) 并初始化 OLE2 RegisterDragDrop 子系统
            HRESULT oleHr = OleInitialize(nullptr);
            bool usedOleInit = SUCCEEDED(oleHr);
            bool usedComFallback = false;
            if (!usedOleInit)
            {
                HRESULT comHr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
                usedComFallback = SUCCEEDED(comHr);
            }

            for (;;)
            {
                PumpPendingStaMessages();

                std::optional<SafeCancelRequest> cancelReq;
                std::optional<ProbeRequest> probeReq;
                {
                    std::lock_guard<std::mutex> lk(queueMutex);
                    if (!pendingCancels.empty())
                    {
                        cancelReq = pendingCancels.front();
                        pendingCancels.pop_front();
                    }
                    else if (pendingProbe.has_value())
                    {
                        probeReq = *pendingProbe;
                        pendingProbe.reset();
                    }
                    else if (wakeEvent && !stopping.load(std::memory_order_acquire))
                    {
                        ResetEvent(wakeEvent);
                    }
                }

                if (cancelReq.has_value())
                {
                    ExecuteSafeSourceCancelOnStaThread(*cancelReq);
                    continue;
                }
                if (probeReq.has_value())
                {
                    ExecuteProbeOnStaThread(*probeReq);
                    continue;
                }
                if (stopping.load(std::memory_order_acquire))
                {
                    break;
                }

                if (wakeEvent)
                {
                    MsgWaitForMultipleObjects(1, &wakeEvent, FALSE, INFINITE, QS_ALLINPUT);
                }
                else
                {
                    Sleep(10);
                }
            }

            PumpPendingStaMessages();
            if (usedOleInit)
            {
                OleUninitialize();
            }
            else if (usedComFallback)
            {
                CoUninitialize();
            }
        }
    };

    WinDragSessionMonitor::WinDragSessionMonitor()
        : m_impl(std::make_unique<Impl>())
    {
    }

    WinDragSessionMonitor::~WinDragSessionMonitor()
    {
        Stop();
    }

    bool WinDragSessionMonitor::Start(
        ProbeCompletedCallback onProbeCompleted,
        InjectSyntheticLeftUpCallback onInjectSyntheticLeftUp)
    {
        Stop();
        m_impl->stopping.store(false, std::memory_order_release);
        m_impl->activeGestureId.store(0, std::memory_order_release);
        {
            std::lock_guard<std::mutex> lk(m_impl->queueMutex);
            m_impl->lastSubmittedGestureId = 0;
            m_impl->lastSubmittedAttempt = 0;
            m_impl->pendingProbe.reset();
            m_impl->pendingCancels.clear();
        }
        m_impl->onProbeCompleted = std::move(onProbeCompleted);
        m_impl->onInjectSyntheticLeftUp = std::move(onInjectSyntheticLeftUp);
        m_impl->wakeEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!m_impl->wakeEvent)
        {
            return false;
        }
        try
        {
            m_impl->staThread = std::thread([this] { m_impl->StaThreadMain(); });
        }
        catch (...)
        {
            CloseHandle(m_impl->wakeEvent);
            m_impl->wakeEvent = nullptr;
            return false;
        }
        return true;
    }

    void WinDragSessionMonitor::Stop()
    {
        if (!m_impl) return;
        m_impl->stopping.store(true, std::memory_order_release);
        m_impl->activeGestureId.store(0, std::memory_order_release);
        if (m_impl->wakeEvent)
        {
            SetEvent(m_impl->wakeEvent);
        }
        if (m_impl->staThread.joinable())
        {
            m_impl->staThread.join();
        }
        if (m_impl->wakeEvent)
        {
            CloseHandle(m_impl->wakeEvent);
            m_impl->wakeEvent = nullptr;
        }
        {
            std::lock_guard<std::mutex> lk(m_impl->queueMutex);
            m_impl->lastSubmittedGestureId = 0;
            m_impl->lastSubmittedAttempt = 0;
            m_impl->pendingProbe.reset();
            m_impl->pendingCancels.clear();
        }
    }

    void WinDragSessionMonitor::RequestProbeAsync(
        uint64_t gestureId,
        int startX,
        int startY,
        int curX,
        int curY,
        bool isRemote,
        uint32_t probeAttempt) noexcept
    {
        if (!m_impl || gestureId == 0 || m_impl->stopping.load(std::memory_order_acquire))
        {
            return;
        }
        uint32_t const normalizedAttempt = (probeAttempt == 0) ? 1u : probeAttempt;
        {
            std::lock_guard<std::mutex> lk(m_impl->queueMutex);
            if (m_impl->lastSubmittedGestureId == gestureId && m_impl->lastSubmittedAttempt == normalizedAttempt)
            {
                return;
            }
            m_impl->lastSubmittedGestureId = gestureId;
            m_impl->lastSubmittedAttempt = normalizedAttempt;
            m_impl->activeGestureId.store(gestureId, std::memory_order_release);
            m_impl->pendingProbe = Impl::ProbeRequest{
                gestureId,
                startX,
                startY,
                curX,
                curY,
                isRemote,
                normalizedAttempt
            };
        }
        if (m_impl->wakeEvent)
        {
            SetEvent(m_impl->wakeEvent);
        }
    }

    void WinDragSessionMonitor::CancelAndInvalidateGesture() noexcept
    {
        if (!m_impl) return;
        m_impl->activeGestureId.store(0, std::memory_order_release);
        {
            std::lock_guard<std::mutex> lk(m_impl->queueMutex);
            m_impl->lastSubmittedGestureId = 0;
            m_impl->lastSubmittedAttempt = 0;
            m_impl->pendingProbe.reset();
        }
        if (m_impl->wakeEvent)
        {
            SetEvent(m_impl->wakeEvent);
        }
    }

    void WinDragSessionMonitor::ExecuteSafeSourceCancelAsync(
        uintptr_t captureHwndValue,
        int parkedX,
        int parkedY,
        bool injectSyntheticLeftUp) noexcept
    {
        if (!m_impl || m_impl->stopping.load(std::memory_order_acquire))
        {
            return;
        }
        {
            std::lock_guard<std::mutex> lk(m_impl->queueMutex);
            m_impl->pendingCancels.push_back(Impl::SafeCancelRequest{
                captureHwndValue,
                parkedX,
                parkedY,
                injectSyntheticLeftUp
            });
        }
        if (m_impl->wakeEvent)
        {
            SetEvent(m_impl->wakeEvent);
        }
    }
} // namespace SoftKvm

#else // Non-Windows host stub

namespace SoftKvm
{
    struct WinDragSessionMonitor::Impl {};
    WinDragSessionMonitor::WinDragSessionMonitor() : m_impl(std::make_unique<Impl>()) {}
    WinDragSessionMonitor::~WinDragSessionMonitor() = default;
    bool WinDragSessionMonitor::Start(ProbeCompletedCallback, InjectSyntheticLeftUpCallback) { return true; }
    void WinDragSessionMonitor::Stop() {}
    void WinDragSessionMonitor::RequestProbeAsync(uint64_t, int, int, int, int, bool, uint32_t) noexcept {}
    void WinDragSessionMonitor::CancelAndInvalidateGesture() noexcept {}
    void WinDragSessionMonitor::ExecuteSafeSourceCancelAsync(uintptr_t, int, int, bool) noexcept {}
} // namespace SoftKvm

#endif
