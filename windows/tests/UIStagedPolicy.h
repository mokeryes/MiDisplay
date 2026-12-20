#pragma once
#include "../UITransition.h"

// Historical partial deployment inputs for isolated route tests only.
namespace UITransition {
struct StagedPolicy {
        static Policy Parse(std::wstring_view enable, std::wstring_view legacy,
                            std::wstring_view mask, std::wstring_view theme,
                            std::wstring_view uiNew = L"")
        {
            if (!legacy.empty() && legacy != L"0") return {};
            bool const p1Enabled = (enable == L"1");
            bool const uiNewEnabled = (uiNew == L"1");
            if (!p1Enabled && !uiNewEnabled) return {};
            unsigned bits = 0;
            if (mask.empty())
            {
                // P4c default: M0..M7 (all 15 target pages) = 255
                bits = uiNewEnabled ? 255u : 0u;
            }
            else
            {
                for (auto digit : mask)
                {
                    if (digit < L'0' || digit > L'9') { bits = 0; break; }
                    bits = bits * 10 + static_cast<unsigned>(digit - L'0');
                    if (bits > 255) { bits = 0; break; }
                }
            }
            return {true, bits, theme == L"1"};
        }
};
}
