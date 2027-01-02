#pragma once

// MiDisplay Windows 防火墙入站规则非提权只读查询工具：
// - 使用原生 COM INetFwPolicy2 / INetFwRules / INetFwRule 只读探测，无需管理员权限或外部子进程
// - 校验 UDP 49527（局域网发现）、UDP 49530（跨设备音频媒体流）与 TCP 49528-49529（控制与数据传输）入站放行规则均已启用
// - 优先按规范名称 O(1) 精确查找，未命中时回退枚举全部入站规则以兼容旧版或自定义规则名称

#include <cstdint>
#include <string_view>

#ifdef _WIN32

#include <windows.h>
#include <objbase.h>
#include <oleauto.h>
#include <netfw.h>

#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "oleaut32.lib")

#endif

namespace MiDisplay::Firewall
{
    inline constexpr wchar_t kEngineExeBasename[] = L"midisplayd.exe";
    inline constexpr wchar_t kDiscoveryRuleName[] = L"MiDisplay Discovery (UDP 49527)";
    inline constexpr wchar_t kAudioRuleName[] = L"MiDisplay Audio (UDP 49530)";
    inline constexpr wchar_t kSynergyRuleName[] = L"MiDisplay Synergy (TCP 49528-49529)";
    inline constexpr uint16_t kDiscoveryUdpPort = 49527u;
    inline constexpr uint16_t kAudioMediaUdpPort = 49530u;
    inline constexpr uint16_t kSynergyTcpControlPort = 49528u;
    inline constexpr uint16_t kSynergyTcpBulkPort = 49529u;

    namespace detail
    {
        inline std::wstring_view TrimAsciiWhitespace(std::wstring_view sv) noexcept
        {
            while (!sv.empty() && (sv.front() == L' ' || sv.front() == L'\t' || sv.front() == L'\r' || sv.front() == L'\n'))
            {
                sv.remove_prefix(1u);
            }
            while (!sv.empty() && (sv.back() == L' ' || sv.back() == L'\t' || sv.back() == L'\r' || sv.back() == L'\n'))
            {
                sv.remove_suffix(1u);
            }
            return sv;
        }

        inline bool ParsePortNumber(std::wstring_view token, uint16_t& outPort) noexcept
        {
            token = TrimAsciiWhitespace(token);
            if (token.empty() || token.size() > 5u)
            {
                return false;
            }
            uint32_t val = 0u;
            for (wchar_t ch : token)
            {
                if (ch < L'0' || ch > L'9')
                {
                    return false;
                }
                val = val * 10u + static_cast<uint32_t>(ch - L'0');
                if (val > 65535u)
                {
                    return false;
                }
            }
            if (val == 0u)
            {
                return false;
            }
            outPort = static_cast<uint16_t>(val);
            return true;
        }

        // 解析 INetFwRule::LocalPorts（如 "49527"、"49528-49529"、"49528,49529"），精确判定是否包含目标端口。
        // 故意不匹配 "*" 通配符，防止无关系统放行规则造成误判。
        inline bool PortSpecContainsPort(std::wstring_view spec, uint16_t targetPort) noexcept
        {
            size_t pos = 0u;
            while (pos < spec.size())
            {
                size_t const comma = spec.find(L',', pos);
                std::wstring_view const part = TrimAsciiWhitespace(
                    comma == std::wstring_view::npos ? spec.substr(pos) : spec.substr(pos, comma - pos));

                if (!part.empty())
                {
                    size_t const dash = part.find(L'-');
                    if (dash == std::wstring_view::npos)
                    {
                        uint16_t port = 0u;
                        if (ParsePortNumber(part, port) && port == targetPort)
                        {
                            return true;
                        }
                    }
                    else
                    {
                        uint16_t lo = 0u;
                        uint16_t hi = 0u;
                        if (ParsePortNumber(part.substr(0u, dash), lo)
                            && ParsePortNumber(part.substr(dash + 1u), hi)
                            && lo <= hi
                            && targetPort >= lo
                            && targetPort <= hi)
                        {
                            return true;
                        }
                    }
                }

                if (comma == std::wstring_view::npos)
                {
                    break;
                }
                pos = comma + 1u;
            }
            return false;
        }

        // 校验规则的 ApplicationName 是否适用于当前服务引擎 midisplayd.exe：
        // - 空（未绑定特定程序的端口级规则）-> 适用；
        // - 明确绑定至 midisplayd.exe（忽略路径与大小写）-> 适用；
        // - 明确绑定至旧版 MiDisplay.exe 或其他无关可执行文件 -> 不适用，防止改名后误判放行。
        inline bool IsRuleApplicationCompatibleWithEngine(std::wstring_view appName) noexcept
        {
            appName = TrimAsciiWhitespace(appName);
            if (appName.empty())
            {
                return true;
            }
            size_t const slash = appName.find_last_of(L"\\/");
            std::wstring_view const base = (slash == std::wstring_view::npos) ? appName : appName.substr(slash + 1u);
            constexpr std::wstring_view kExpected(kEngineExeBasename);
            if (base.size() != kExpected.size())
            {
                return false;
            }
            for (size_t i = 0u; i < base.size(); ++i)
            {
                wchar_t const a = (base[i] >= L'A' && base[i] <= L'Z')
                    ? static_cast<wchar_t>(base[i] - L'A' + L'a')
                    : base[i];
                if (a != kExpected[i])
                {
                    return false;
                }
            }
            return true;
        }

        struct RuleMatchState
        {
            bool udpDiscoveryAllowed{ false };
            bool udpAudioMediaAllowed{ false };
            bool tcpControlAllowed{ false };
            bool tcpBulkAllowed{ false };

            bool AllSatisfied() const noexcept
            {
                return udpDiscoveryAllowed
                    && udpAudioMediaAllowed
                    && tcpControlAllowed
                    && tcpBulkAllowed;
            }
        };

        inline void EvaluatePortSpecAgainstMiDisplayPorts(
            bool isUdp,
            bool isTcp,
            std::wstring_view portSpec,
            RuleMatchState& state) noexcept
        {
            if (isUdp)
            {
                if (!state.udpDiscoveryAllowed && PortSpecContainsPort(portSpec, kDiscoveryUdpPort))
                {
                    state.udpDiscoveryAllowed = true;
                }
                if (!state.udpAudioMediaAllowed && PortSpecContainsPort(portSpec, kAudioMediaUdpPort))
                {
                    state.udpAudioMediaAllowed = true;
                }
            }
            else if (isTcp)
            {
                if (!state.tcpControlAllowed && PortSpecContainsPort(portSpec, kSynergyTcpControlPort))
                {
                    state.tcpControlAllowed = true;
                }
                if (!state.tcpBulkAllowed && PortSpecContainsPort(portSpec, kSynergyTcpBulkPort))
                {
                    state.tcpBulkAllowed = true;
                }
            }
        }

#ifdef _WIN32
        struct ScopedComInit
        {
            bool shouldUninit{ false };
            bool usable{ false };

            ScopedComInit() noexcept
            {
                HRESULT const hr = ::CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
                if (hr == S_OK || hr == S_FALSE)
                {
                    shouldUninit = true;
                    usable = true;
                }
                else if (hr == RPC_E_CHANGED_MODE)
                {
                    // 当前线程已按其他套间模式初始化 COM，可直接复用且绝不调用 CoUninitialize
                    shouldUninit = false;
                    usable = true;
                }
            }

            ~ScopedComInit() noexcept
            {
                if (shouldUninit)
                {
                    ::CoUninitialize();
                }
            }

            ScopedComInit(ScopedComInit const&) = delete;
            ScopedComInit& operator=(ScopedComInit const&) = delete;
        };

        template <typename T>
        struct ScopedComPtr
        {
            T* ptr{ nullptr };

            ScopedComPtr() noexcept = default;
            ~ScopedComPtr() noexcept
            {
                Reset();
            }

            ScopedComPtr(ScopedComPtr const&) = delete;
            ScopedComPtr& operator=(ScopedComPtr const&) = delete;

            void Reset() noexcept
            {
                if (ptr != nullptr)
                {
                    ptr->Release();
                    ptr = nullptr;
                }
            }

            T** Put() noexcept
            {
                Reset();
                return &ptr;
            }
        };

        struct ScopedBstr
        {
            BSTR value{ nullptr };

            ScopedBstr() noexcept = default;
            explicit ScopedBstr(wchar_t const* text) noexcept
                : value(text != nullptr ? ::SysAllocString(text) : nullptr)
            {
            }

            ~ScopedBstr() noexcept
            {
                if (value != nullptr)
                {
                    ::SysFreeString(value);
                    value = nullptr;
                }
            }

            ScopedBstr(ScopedBstr const&) = delete;
            ScopedBstr& operator=(ScopedBstr const&) = delete;

            std::wstring_view View() const noexcept
            {
                if (value == nullptr)
                {
                    return {};
                }
                return std::wstring_view(value, ::SysStringLen(value));
            }
        };

        inline bool IsRuleEnabledInboundAllow(INetFwRule* rule) noexcept
        {
            if (rule == nullptr)
            {
                return false;
            }
            VARIANT_BOOL enabled = VARIANT_FALSE;
            if (FAILED(rule->get_Enabled(&enabled)) || enabled != VARIANT_TRUE)
            {
                return false;
            }
            NET_FW_RULE_DIRECTION direction = NET_FW_RULE_DIR_MAX;
            if (FAILED(rule->get_Direction(&direction)) || direction != NET_FW_RULE_DIR_IN)
            {
                return false;
            }
            NET_FW_ACTION action = NET_FW_ACTION_MAX;
            if (FAILED(rule->get_Action(&action)) || action != NET_FW_ACTION_ALLOW)
            {
                return false;
            }
            return true;
        }

        inline void EvaluateRuleAgainstMiDisplayPorts(INetFwRule* rule, RuleMatchState& state) noexcept
        {
            if (!IsRuleEnabledInboundAllow(rule))
            {
                return;
            }

            ScopedBstr appName;
            if (SUCCEEDED(rule->get_ApplicationName(&appName.value)) && appName.value != nullptr)
            {
                if (!IsRuleApplicationCompatibleWithEngine(appName.View()))
                {
                    return;
                }
            }

            LONG protocol = 0;
            if (FAILED(rule->get_Protocol(&protocol)))
            {
                return;
            }

            bool const isUdp = (protocol == static_cast<LONG>(NET_FW_IP_PROTOCOL_UDP));
            bool const isTcp = (protocol == static_cast<LONG>(NET_FW_IP_PROTOCOL_TCP));
            if (!isUdp && !isTcp)
            {
                return;
            }

            ScopedBstr localPorts;
            if (FAILED(rule->get_LocalPorts(&localPorts.value)) || localPorts.value == nullptr)
            {
                return;
            }

            std::wstring_view const portSpec = localPorts.View();
            EvaluatePortSpecAgainstMiDisplayPorts(isUdp, isTcp, portSpec, state);
        }

        inline void CheckNamedRule(INetFwRules* rules, wchar_t const* ruleName, RuleMatchState& state) noexcept
        {
            if (rules == nullptr || ruleName == nullptr)
            {
                return;
            }
            ScopedBstr nameBstr(ruleName);
            if (nameBstr.value == nullptr)
            {
                return;
            }
            ScopedComPtr<INetFwRule> rule;
            if (SUCCEEDED(rules->Item(nameBstr.value, rule.Put())) && rule.ptr != nullptr)
            {
                EvaluateRuleAgainstMiDisplayPorts(rule.ptr, state);
            }
        }
#endif
    } // namespace detail

    inline bool AreMiDisplayFirewallRulesAllowed() noexcept
    {
#ifdef _WIN32
        try
        {
            detail::ScopedComInit comInit;
            if (!comInit.usable)
            {
                return false;
            }

            detail::ScopedComPtr<INetFwPolicy2> policy;
            HRESULT hr = ::CoCreateInstance(
                __uuidof(NetFwPolicy2),
                nullptr,
                CLSCTX_INPROC_SERVER,
                __uuidof(INetFwPolicy2),
                reinterpret_cast<void**>(policy.Put()));
            if (FAILED(hr) || policy.ptr == nullptr)
            {
                return false;
            }

            detail::ScopedComPtr<INetFwRules> rules;
            hr = policy.ptr->get_Rules(rules.Put());
            if (FAILED(hr) || rules.ptr == nullptr)
            {
                return false;
            }

            detail::RuleMatchState state{};

            // 1. 快路径：直接按规范规则名 O(1) 探测
            detail::CheckNamedRule(rules.ptr, kDiscoveryRuleName, state);
            detail::CheckNamedRule(rules.ptr, kAudioRuleName, state);
            detail::CheckNamedRule(rules.ptr, kSynergyRuleName, state);
            if (state.AllSatisfied())
            {
                return true;
            }

            // 2. 兼容回退：枚举全部入站规则，匹配旧版名称（如 "MiDisplay Discovery" / "MiDisplay Synergy ..."）或手动放行规则
            detail::ScopedComPtr<IUnknown> enumUnk;
            hr = rules.ptr->get__NewEnum(enumUnk.Put());
            if (FAILED(hr) || enumUnk.ptr == nullptr)
            {
                return false;
            }

            detail::ScopedComPtr<IEnumVARIANT> enumerator;
            hr = enumUnk.ptr->QueryInterface(
                __uuidof(IEnumVARIANT),
                reinterpret_cast<void**>(enumerator.Put()));
            if (FAILED(hr) || enumerator.ptr == nullptr)
            {
                return false;
            }

            VARIANT item;
            ::VariantInit(&item);
            ULONG fetched = 0u;
            while (enumerator.ptr->Next(1u, &item, &fetched) == S_OK && fetched == 1u)
            {
                if (V_VT(&item) == VT_DISPATCH && V_DISPATCH(&item) != nullptr)
                {
                    detail::ScopedComPtr<INetFwRule> rule;
                    if (SUCCEEDED(V_DISPATCH(&item)->QueryInterface(
                            __uuidof(INetFwRule),
                            reinterpret_cast<void**>(rule.Put())))
                        && rule.ptr != nullptr)
                    {
                        detail::EvaluateRuleAgainstMiDisplayPorts(rule.ptr, state);
                    }
                }
                ::VariantClear(&item);
                fetched = 0u;

                if (state.AllSatisfied())
                {
                    return true;
                }
            }
            ::VariantClear(&item);
            return state.AllSatisfied();
        }
        catch (...)
        {
            return false;
        }
#else
        return false;
#endif
    }
} // namespace MiDisplay::Firewall
