#include "pch.h"
#include "UIP4ClipFilesPage.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "ClipboardAndFileSync.h"
#include "Config.h"
#include "TransferCapsuleHud.h"
#include "UIBaseComponents.h"

using namespace winrt;
using namespace winrt::Microsoft::UI::Xaml;
using namespace winrt::Microsoft::UI::Xaml::Controls;

namespace
{
    namespace P4 = UIP4LinkKvmTransfer;
    namespace TP = TrayProtocol;

    struct SharedArmedIndexSinks
    {
        std::vector<UIBase::Base01Group>& groups;
        std::vector<UIBase::Base02Button>& buttons;
        std::vector<UIBase::Base09StatusReadout>& readouts;
        std::vector<UIBase::Base10InlineNotice>& notices;
    };

    // Shared File-02 armed remote file index card builder (used by both Clip and Files pages).
    // Hidden completely when !armed.isVisible.
    void BuildArmedFileIndexHost(
        Border const& host,
        UITheme::ThemeSnapshot const& snap,
        P4::ArmedFileIndexModel const& armed,
        std::shared_ptr<bool> const& alive,
        std::function<void(TP::Command, int)> const& postCommand,
        SharedArmedIndexSinks& sinks)
    {
        host.Child(nullptr);
        if (!armed.isVisible)
        {
            host.Visibility(Visibility::Collapsed);
            return;
        }

        StackPanel body;
        body.Orientation(Orientation::Vertical);
        body.Spacing(10.0);

        std::wstring summary = L"\u5171 " + std::to_wstring((std::max)(1, armed.itemCount)) + L" \u9879";
        if (armed.hasDirectories)
        {
            summary += L"\uFF08\u542B\u6587\u4EF6\u5939\uFF09";
        }
        if (armed.knownBytes > 0u)
        {
            summary += L" \u00B7 " + TransferHud::FormatByteSizeW(armed.knownBytes);
        }

        UIBase::Base09ReadoutOptions ro{};
        ro.label = L"\u5F85\u7C98\u8D34\u8FDC\u7AEF\u6587\u4EF6\u7D22\u5F15"; // 待粘贴远端文件索引
        ro.value = armed.displayName.empty() ? L"\u8FDC\u7AEF\u6587\u4EF6" : armed.displayName;
        ro.reason = summary + L" \u00B7 \u6E05\u9664\u7D22\u5F15\u4EC5\u79FB\u9664\u5F85\u7C98\u8D34\u63D0\u793A\uFF0C\u4E0D\u4F1A\u53D6\u6D88\u5728\u9014\u4F20\u8F93\u4EFB\u52A1\u3002";
        ro.tone = UITheme::SemanticTone::Positive;
        sinks.readouts.push_back(UIBase::CreateBase09StatusReadout(snap, std::move(ro)));
        body.Children().Append(sinks.readouts.back().Root());

        StackPanel actionRow;
        actionRow.Orientation(Orientation::Horizontal);
        actionRow.Spacing(8.0);

        UIBase::Base02ButtonOptions pasteBtn{};
        pasteBtn.label = L"\u7C98\u8D34\u81F3\u9ED8\u8BA4\u76EE\u5F55"; // 粘贴至默认目录
        pasteBtn.leadingGlyph = L"\uE77F";
        pasteBtn.variant = UIBase::Base02Variant::Prominent;
        pasteBtn.minHeight = 32.0;
        pasteBtn.accessibleName = L"\u5C06\u5F85\u7C98\u8D34\u8FDC\u7AEF\u6587\u4EF6\u62C9\u53D6\u81F3\u9ED8\u8BA4\u63A5\u6536\u76EE\u5F55";
        pasteBtn.onClick = [alive, postCommand] {
            if (!alive || !*alive) return;
            if (postCommand) postCommand(TP::Command::PasteRemoteFilesToDefault, 0);
        };
        sinks.buttons.push_back(UIBase::CreateBase02ActionButton(snap, std::move(pasteBtn)));
        actionRow.Children().Append(sinks.buttons.back().Root());

        UIBase::Base02ButtonOptions dismissBtn{};
        dismissBtn.label = L"\u6E05\u9664\u7D22\u5F15"; // 清除索引
        dismissBtn.variant = UIBase::Base02Variant::Outlined;
        dismissBtn.minHeight = 32.0;
        dismissBtn.accessibleName = L"\u6E05\u9664\u5F85\u7C98\u8D34\u6587\u4EF6\u7D22\u5F15";
        dismissBtn.onClick = [alive, postCommand] {
            if (!alive || !*alive) return;
            if (postCommand) postCommand(TP::Command::DismissRemoteFileIndex, 0);
        };
        sinks.buttons.push_back(UIBase::CreateBase02ActionButton(snap, std::move(dismissBtn)));
        actionRow.Children().Append(sinks.buttons.back().Root());

        body.Children().Append(actionRow);

        UIBase::Base01GroupOptions grpOpts{};
        grpOpts.title = L"\u5F85\u7C98\u8D34\u6587\u4EF6\u7D22\u5F15"; // 待粘贴文件索引
        sinks.groups.push_back(UIBase::CreateBase01Group(snap, body, std::move(grpOpts)));
        host.Child(sinks.groups.back().Root());
        host.Visibility(Visibility::Visible);
    }

    UIBase::Base11Stage MapToBase11Stage(P4::TransferTaskItem const& task) noexcept
    {
        switch (task.phase)
        {
        case P4::TransferPhase::Preparing:
            return UIBase::Base11Stage::Indeterminate;
        case P4::TransferPhase::Running:
            return (task.totalBytes > 0u) ? UIBase::Base11Stage::Determinate : UIBase::Base11Stage::Indeterminate;
        case P4::TransferPhase::Verifying:
            return UIBase::Base11Stage::Verifying;
        case P4::TransferPhase::Paused:
            return UIBase::Base11Stage::Paused;
        case P4::TransferPhase::Completed:
            return UIBase::Base11Stage::Completed;
        case P4::TransferPhase::Failed:
        case P4::TransferPhase::Cancelled:
            return UIBase::Base11Stage::Failed;
        case P4::TransferPhase::Idle:
        default:
            return UIBase::Base11Stage::Indeterminate;
        }
    }

    std::wstring BuildTaskDetailText(P4::TransferTaskItem const& task)
    {
        std::wstring out;
        if (task.direction == P4::TransferDirection::Sending)
        {
            out += L"\u53D1\u9001"; // 发送
        }
        else if (task.direction == P4::TransferDirection::Receiving)
        {
            out += L"\u63A5\u6536"; // 接收
        }

        if (task.totalFiles > 0)
        {
            if (!out.empty()) out += L" \u00B7 ";
            out += std::to_wstring(task.filesDone) + L"/" + std::to_wstring(task.totalFiles) + L" \u4E2A\u6587\u4EF6";
        }
        if (task.totalBytes > 0u)
        {
            if (!out.empty()) out += L" \u00B7 ";
            out += TransferHud::FormatByteSizeW(task.bytesDone) + L" / " + TransferHud::FormatByteSizeW(task.totalBytes);
        }
        else if (task.bytesDone > 0u)
        {
            if (!out.empty()) out += L" \u00B7 ";
            out += TransferHud::FormatByteSizeW(task.bytesDone);
        }

        if (task.phase == P4::TransferPhase::Running)
        {
            std::wstring const spd = TransferHud::FormatSpeedW(task.bytesPerSec);
            if (!spd.empty()) out += L" \u00B7 " + spd;
            std::wstring const eta = TransferHud::FormatEtaW(task.etaSeconds);
            if (!eta.empty()) out += L" \u00B7 " + eta;
        }
        else if (task.phase == P4::TransferPhase::Verifying)
        {
            out += L" \u00B7 \u6B63\u5728\u6821\u9A8C\u5E76\u843D\u76D8\uFF0C\u5B8C\u6210\u540E\u5F00\u653E\u5B9A\u4F4D";
        }
        else if (task.phase == P4::TransferPhase::Paused)
        {
            out += L" \u00B7 \u5DF2\u6682\u505C";
        }
        else if (task.phase == P4::TransferPhase::Cancelled)
        {
            out += L" \u00B7 \u5DF2\u53D6\u6D88";
        }
        else if (task.phase == P4::TransferPhase::Failed && !task.error.empty())
        {
            out += L" \u00B7 " + task.error;
        }
        else if (task.phase == P4::TransferPhase::Completed && task.isDropFallback)
        {
            out += L" \u00B7 \u62D6\u653E\u843D\u70B9\u4E0D\u53EF\u5199\uFF0C\u5DF2\u56DE\u9000\u4FDD\u5B58\u81F3\u9ED8\u8BA4\u76EE\u5F55";
        }
        return out;
    }

    std::wstring BuildQueueSummaryTitle(P4::TransferQueueSummary const& q)
    {
        switch (q.state)
        {
        case P4::TransferQueueState::Empty:      return L"\u7A7A\u95F2";     // 空闲
        case P4::TransferQueueState::Active:     return L"\u4F20\u8F93\u4E2D"; // 传输中
        case P4::TransferQueueState::PausedOnly: return L"\u5DF2\u6682\u505C"; // 已暂停 (NEVER "传输中"!)
        case P4::TransferQueueState::Finished:   return L"\u5DF2\u7ED3\u675F"; // 已结束
        }
        return L"\u7A7A\u95F2";
    }

    UITheme::SemanticTone BuildQueueSummaryTone(P4::TransferQueueSummary const& q) noexcept
    {
        switch (q.state)
        {
        case P4::TransferQueueState::Active:     return UITheme::SemanticTone::Positive;
        case P4::TransferQueueState::PausedOnly: return UITheme::SemanticTone::Warning;
        case P4::TransferQueueState::Finished:
            return q.failedCount > 0u ? UITheme::SemanticTone::Error : UITheme::SemanticTone::Positive;
        case P4::TransferQueueState::Empty:
        default:
            return UITheme::SemanticTone::Neutral;
        }
    }
} // namespace

// =============================================================================
// UIP4ClipboardPage (Page::Clip: File-01 single toggle, File-02 armed index)
// =============================================================================

struct UIP4ClipboardPage::Impl
{
    TP::Snapshot const& state;
    UIP3ThemeRuntime& themeRuntime;
    Callbacks callbacks;
    std::shared_ptr<bool> aliveFlag;

    Border toggleCardHost{ nullptr };
    Border armedIndexHost{ nullptr };
    Border navCardHost{ nullptr };

    // Persistent single toggle control
    std::unique_ptr<UIBase::Base01Group> toggleGroup;
    std::unique_ptr<UIBase::Base04ToggleControl> sharedToggle;
    std::optional<UIBase::Base03SettingsRow> toggleRow;
    std::optional<UIBase::Base09StatusReadout> policyReadout;
    std::optional<UIBase::Base10InlineNotice> noHistoryNotice;

    // Dynamic widgets
    std::vector<UIBase::Base01Group> groups;
    std::vector<UIBase::Base02Button> buttons;
    std::vector<UIBase::Base03SettingsRow> rows;
    std::vector<UIBase::Base09StatusReadout> readouts;
    std::vector<UIBase::Base10InlineNotice> notices;

    std::wstring lastSig;

    Impl(TP::Snapshot const& s, UIP3ThemeRuntime& tr, Callbacks cbs, std::shared_ptr<bool> a)
        : state(s), themeRuntime(tr), callbacks(std::move(cbs)), aliveFlag(std::move(a))
    {}

    void BuildRoot(StackPanel const& root)
    {
        auto const& snap = themeRuntime.Snapshot();
        auto const policy = P4::ProjectClipboardSharePolicy(state);

        // File-01 persistent single toggle card
        StackPanel body;
        body.Orientation(Orientation::Vertical);
        body.Spacing(10.0);

        sharedToggle = std::make_unique<UIBase::Base04ToggleControl>(snap, policy.sharedEnabled, false);
        sharedToggle->SetAccessibleName(L"\u526A\u8D34\u677F\u4E0E\u8DE8\u673A\u6587\u4EF6\u5171\u4EAB\u5F00\u5173");
        sharedToggle->OnRequestedValue([this, alive = aliveFlag](bool desired) {
            if (!alive || !*alive) return;
            Config::SetClipboardSyncEnabled(desired);
            if (sharedToggle) sharedToggle->SetConfirmedValue(desired, true);
            if (callbacks.postCommand)
            {
                callbacks.postCommand(TP::Command::SetClipboardSyncEnabled, desired ? 1 : 0);
            }
        });

        UIBase::Base03RowOptions rowOpts{};
        rowOpts.title = L"\u526A\u8D34\u677F\u4E0E\u6587\u4EF6\u5171\u4EAB"; // 剪贴板与文件共享
        rowOpts.summary = policy.scopeDescription + L"\uFF08\u6587\u5B57\u3001\u56FE\u7247\u4E0E\u6587\u4EF6\u7D22\u5F15\u540C\u6B65\uFF09";
        rowOpts.iconGlyph = L"\uE77F";
        rowOpts.mode = UIBase::Base03Mode::ReadOnly;
        rowOpts.trailingControl = sharedToggle->Root();
        toggleRow = UIBase::CreateBase03SettingsRow(snap, std::move(rowOpts));
        body.Children().Append(toggleRow->Root());

        UIBase::Base09ReadoutOptions ro{};
        ro.label = L"\u540C\u6B65\u72B6\u6001";
        ro.value = policy.canSyncNow ? L"\u5DF2\u5C31\u7EEA" : (policy.sharedEnabled ? L"\u7B49\u5F85\u5BF9\u7AEF\u8FDE\u63A5" : L"\u5DF2\u5173\u95ED");
        ro.tone = policy.canSyncNow ? UITheme::SemanticTone::Positive : UITheme::SemanticTone::Neutral;
        policyReadout = UIBase::CreateBase09StatusReadout(snap, std::move(ro));
        body.Children().Append(policyReadout->Root());

        UIBase::Base10NoticeOptions priv{};
        priv.kind = UIBase::Base10NoticeKind::Empty;
        priv.title = L"\u4E0D\u4FDD\u5B58\u526A\u8D34\u677F\u5386\u53F2\u8BB0\u5F55"; // 不保存剪贴板历史记录
        priv.reason = L"\u4EC5\u5728\u53CC\u673A\u5B9E\u65F6\u540C\u6B65\u5F53\u524D\u526A\u8D34\u677F\u5185\u5BB9\uFF0C\u81EA\u52A8\u8FC7\u6EE4\u7CFB\u7EDF\u9690\u79C1/\u5BC6\u7801\u683C\u5F0F\uFF0C\u4E0D\u843D\u76D8\u7559\u5B58\u5386\u53F2\u3002";
        noHistoryNotice = UIBase::CreateBase10InlineNotice(snap, std::move(priv));
        body.Children().Append(noHistoryNotice->Root());

        UIBase::Base01GroupOptions grpOpts{};
        grpOpts.title = L"\u526A\u8D34\u677F\u5171\u4EAB\u603B\u5F00\u5173";
        grpOpts.subtitle = L"\u4E0E\u300C\u6587\u4EF6\u4F20\u8F93\u300D\u9875\u5171\u4EAB\u540C\u4E00\u5F00\u5173\uFF0C\u4E0D\u62C6\u5206\u72EC\u7ACB\u63A7\u5236";
        toggleGroup = std::make_unique<UIBase::Base01Group>(
            UIBase::CreateBase01Group(snap, body, std::move(grpOpts)));

        toggleCardHost = Border();
        toggleCardHost.Child(toggleGroup->Root());
        root.Children().Append(toggleCardHost);

        armedIndexHost = Border();
        armedIndexHost.Visibility(Visibility::Collapsed);
        root.Children().Append(armedIndexHost);

        navCardHost = Border();
        root.Children().Append(navCardHost);
    }

    void Sync(bool force)
    {
        auto const& snap = themeRuntime.Snapshot();
        auto const policy = P4::ProjectClipboardSharePolicy(state);
        auto const armed = P4::ArmedFileIndexModel::FromSnapshot(state);

        if (sharedToggle)
        {
            sharedToggle->SetConfirmedValue(policy.sharedEnabled, true);
        }
        if (policyReadout)
        {
            std::wstring val = policy.canSyncNow
                ? L"\u5DF2\u5C31\u7EEA"
                : (policy.sharedEnabled ? L"\u7B49\u5F85\u5BF9\u7AEF\u8FDE\u63A5" : L"\u5DF2\u5173\u95ED");
            std::wstring reason = policy.canSyncNow
                ? L"\u6587\u5B57\u3001\u56FE\u7247\u4E0E\u6587\u4EF6\u7D22\u5F15\u540C\u6B65\u5DF2\u542F\u7528"
                : (policy.sharedEnabled
                    ? L"\u5F00\u5173\u5DF2\u5F00\u542F\uFF0C\u5EFA\u7ACB\u5BF9\u7AEF\u8FDE\u63A5\u540E\u81EA\u52A8\u751F\u6548"
                    : L"\u5DF2\u6682\u505C\u526A\u8D34\u677F\u4E0E\u8DE8\u673A\u6587\u4EF6\u5171\u4EAB");
            policyReadout->Update(
                val, L"", UIBase::Base09Credibility::Normal, reason,
                policy.canSyncNow ? UITheme::SemanticTone::Positive : UITheme::SemanticTone::Neutral);
        }

        std::wstring const sig = std::to_wstring(snap.sequence)
            + L"|" + (armed.isVisible ? L"1" : L"0")
            + L"|" + std::to_wstring(armed.itemCount)
            + L"|" + (armed.hasDirectories ? L"1" : L"0")
            + L"|" + std::to_wstring(armed.knownBytes)
            + L"|" + armed.displayName
            + L"|" + std::to_wstring(state.transferCount);
        if (!force && sig == lastSig) return;
        lastSig = sig;

        armedIndexHost.Child(nullptr);
        navCardHost.Child(nullptr);
        groups.clear();
        buttons.clear();
        rows.clear();
        readouts.clear();
        notices.clear();

        SharedArmedIndexSinks sinks{ groups, buttons, readouts, notices };
        BuildArmedFileIndexHost(armedIndexHost, snap, armed, aliveFlag, callbacks.postCommand, sinks);

        // Quick link to Page::Files
        UIBase::Base02ButtonOptions toFilesBtn{};
        toFilesBtn.label = L"\u524D\u5F80\u6587\u4EF6\u4F20\u8F93"; // 前往文件传输
        toFilesBtn.leadingGlyph = L"\uE8B7";
        toFilesBtn.variant = UIBase::Base02Variant::Standard;
        toFilesBtn.minHeight = 32.0;
        toFilesBtn.accessibleName = L"\u6253\u5F00\u6587\u4EF6\u4F20\u8F93\u9875";
        toFilesBtn.onClick = [this, alive = aliveFlag] {
            if (!alive || !*alive) return;
            if (callbacks.openPage) callbacks.openPage(UITransition::Page::Files);
        };
        buttons.push_back(UIBase::CreateBase02ActionButton(snap, std::move(toFilesBtn)));

        UIBase::Base03RowOptions filesRow{};
        filesRow.title = L"\u6587\u4EF6\u4F20\u8F93\u961F\u5217\u4E0E\u9ED8\u8BA4\u63A5\u6536\u76EE\u5F55";
        filesRow.summary = L"\u67E5\u770B\u5E76\u884C\u4F20\u8F93\u4EFB\u52A1\u3001\u6682\u505C/\u7EE7\u7EED/\u5B9A\u4F4D\u7ED3\u679C\u6216\u4FEE\u6539\u9ED8\u8BA4\u63A5\u6536\u6587\u4EF6\u5939";
        filesRow.iconGlyph = L"\uE8B7";
        filesRow.mode = UIBase::Base03Mode::ReadOnly;
        filesRow.trailingControl = buttons.back().Root();
        rows.push_back(UIBase::CreateBase03SettingsRow(snap, std::move(filesRow)));

        UIBase::Base01GroupOptions navGrp{};
        navGrp.title = L"\u6587\u4EF6\u4F20\u8F93\u5165\u53E3";
        groups.push_back(UIBase::CreateBase01Group(snap, rows.back().Root(), std::move(navGrp)));
        navCardHost.Child(groups.back().Root());
    }

    void ApplyTheme()
    {
        auto const& snap = themeRuntime.Snapshot();
        if (toggleGroup) toggleGroup->ApplySnapshot(snap);
        if (sharedToggle) sharedToggle->ApplySnapshot(snap);
        if (toggleRow) toggleRow->ApplySnapshot(snap);
        if (policyReadout) policyReadout->ApplySnapshot(snap);
        if (noHistoryNotice) noHistoryNotice->ApplySnapshot(snap);
        Sync(true);
    }
};

UIP4ClipboardPage::UIP4ClipboardPage(
    TrayProtocol::Snapshot const& state,
    UIP3ThemeRuntime& themeRuntime,
    Callbacks callbacks)
    : m_impl(std::make_unique<Impl>(state, themeRuntime, std::move(callbacks), m_alive))
{
    m_root = StackPanel();
    m_root.Orientation(Orientation::Vertical);
    m_root.Spacing(14.0);
    m_impl->BuildRoot(m_root);
}

UIP4ClipboardPage::~UIP4ClipboardPage()
{
    if (m_alive) *m_alive = false;
}

void UIP4ClipboardPage::Present(bool force)
{
    if (!m_impl) return;
    m_impl->Sync(force);
}

void UIP4ClipboardPage::ApplyThemeVisuals()
{
    if (!m_impl) return;
    m_impl->ApplyTheme();
}

// =============================================================================
// UIP4FilesPage (Page::Files: File-01 readonly, File-02..06)
// =============================================================================

struct UIP4FilesPage::Impl
{
    TP::Snapshot const& state;
    UIP3ThemeRuntime& themeRuntime;
    Callbacks callbacks;
    std::shared_ptr<bool> aliveFlag;

    Border sharePolicyHost{ nullptr };
    Border armedIndexHost{ nullptr };
    Border transferQueueHost{ nullptr };
    Border receiveDirHost{ nullptr };
    Border dragDropGuideHost{ nullptr };

    P4::PasteDirectoryModel pasteDirModel{};
    std::wstring guardFeedbackText;

    std::vector<UIBase::Base01Group> groups;
    std::vector<UIBase::Base02Button> buttons;
    std::vector<UIBase::Base03SettingsRow> rows;
    std::vector<UIBase::Base09StatusReadout> readouts;
    std::vector<UIBase::Base10InlineNotice> notices;
    std::vector<UIBase::Base11ProgressIndicator> progressBars;
    std::vector<TextBlock> texts;

    std::wstring lastSig;

    Impl(TP::Snapshot const& s, UIP3ThemeRuntime& tr, Callbacks cbs, std::shared_ptr<bool> a)
        : state(s), themeRuntime(tr), callbacks(std::move(cbs)), aliveFlag(std::move(a))
    {
        std::wstring const dir = Config::DefaultPasteDirectory();
        pasteDirModel.currentDirectory = dir;
        pasteDirModel.defaultDirectory = dir;
    }

    void BuildRoot(StackPanel const& root)
    {
        sharePolicyHost = Border();
        root.Children().Append(sharePolicyHost);

        armedIndexHost = Border();
        armedIndexHost.Visibility(Visibility::Collapsed);
        root.Children().Append(armedIndexHost);

        transferQueueHost = Border();
        root.Children().Append(transferQueueHost);

        receiveDirHost = Border();
        root.Children().Append(receiveDirHost);

        dragDropGuideHost = Border();
        root.Children().Append(dragDropGuideHost);
    }

    void DispatchGuardedTransferAction(
        P4::TransferActionKind action,
        uint32_t slotId,
        std::wstring const& peerHostId,
        uint64_t hostGeneration)
    {
        bool ok = false;
        if (callbacks.transferBridge.performTransferAction)
        {
            ok = callbacks.transferBridge.performTransferAction(action, slotId, peerHostId, hostGeneration);
        }
        if (!ok)
        {
            guardFeedbackText = L"\u8BE5\u4F20\u8F93\u4EFB\u52A1\u6240\u5C5E\u4E3B\u673A\u6216\u69FD\u4F4D\u72B6\u6001\u5DF2\u53D8\u66F4\uFF0C\u5DF2\u62E6\u622A\u8FC7\u671F\u64CD\u4F5C\u3002";
            Rebuild(true);
        }
        else if (!guardFeedbackText.empty())
        {
            guardFeedbackText.clear();
            Rebuild(true);
        }
    }

    void Rebuild(bool force)
    {
        auto const& snap = themeRuntime.Snapshot();
        auto const policy = P4::ProjectClipboardSharePolicy(state);
        auto const armed = P4::ArmedFileIndexModel::FromSnapshot(state);
        uint64_t const hostGen = callbacks.transferBridge.getHostGeneration
            ? callbacks.transferBridge.getHostGeneration()
            : 1u;
        auto const tasks = P4::ProjectTransferTasks(state, hostGen);
        auto const queueSummary = P4::BuildTransferQueueSummary(tasks, static_cast<size_t>(TP::MaxTransferSlots));

        std::wstring const liveDir = Config::DefaultPasteDirectory();
        if (!liveDir.empty())
        {
            pasteDirModel.currentDirectory = liveDir;
            if (pasteDirModel.defaultDirectory.empty()) pasteDirModel.defaultDirectory = liveDir;
        }

        // Signature for diffing
        std::wstring sig = std::to_wstring(snap.sequence)
            + L"|" + (policy.sharedEnabled ? L"1" : L"0")
            + L"|" + (policy.peerConnected ? L"1" : L"0")
            + L"|" + (armed.isVisible ? L"1" : L"0")
            + L"|" + std::to_wstring(armed.itemCount) + L"|" + armed.displayName
            + L"|" + std::to_wstring(hostGen)
            + L"|" + pasteDirModel.currentDirectory
            + L"|" + guardFeedbackText;
        for (auto const& t : tasks)
        {
            sig += L"#" + std::to_wstring(t.slotId)
                + L":" + std::to_wstring(static_cast<int>(t.phase))
                + L":" + std::to_wstring(t.percent)
                + L":" + std::to_wstring(t.bytesDone)
                + L":" + std::to_wstring(t.totalBytes)
                + L":" + std::to_wstring(t.filesDone)
                + L":" + (t.isDropFallback ? L"1" : L"0")
                + L":" + t.headline + L":" + t.error;
        }

        if (!force && sig == lastSig) return;
        lastSig = sig;

        sharePolicyHost.Child(nullptr);
        armedIndexHost.Child(nullptr);
        transferQueueHost.Child(nullptr);
        receiveDirHost.Child(nullptr);
        dragDropGuideHost.Child(nullptr);

        groups.clear();
        buttons.clear();
        rows.clear();
        readouts.clear();
        notices.clear();
        progressBars.clear();
        texts.clear();

        // =====================================================================
        // 1. File-01 Read-Only Policy Card (NEVER creates a second split toggle)
        // =====================================================================
        {
            UIBase::Base02ButtonOptions editBtn{};
            editBtn.label = L"\u524D\u5F80\u526A\u8D34\u677F\u9875\u4FEE\u6539"; // 前往剪贴板页修改
            editBtn.variant = UIBase::Base02Variant::Outlined;
            editBtn.minHeight = 30.0;
            editBtn.accessibleName = L"\u524D\u5F80\u526A\u8D34\u677F\u5171\u4EAB\u9875\u4FEE\u6539\u5171\u4EAB\u5F00\u5173";
            editBtn.onClick = [this, alive = aliveFlag] {
                if (!alive || !*alive) return;
                if (callbacks.openPage) callbacks.openPage(UITransition::Page::Clip);
            };
            buttons.push_back(UIBase::CreateBase02ActionButton(snap, std::move(editBtn)));

            UIBase::Base03RowOptions rowOpts{};
            rowOpts.title = policy.sharedEnabled
                ? L"\u526A\u8D34\u677F\u4E0E\u6587\u4EF6\u5171\u4EAB\uFF1A\u5DF2\u5F00\u542F"
                : L"\u526A\u8D34\u677F\u4E0E\u6587\u4EF6\u5171\u4EAB\uFF1A\u5DF2\u5173\u95ED";
            rowOpts.summary = policy.scopeDescription + L"\uFF08\u6B64\u5904\u4E3A\u53EA\u8BFB\u72B6\u6001\u5361\uFF0C\u4E0D\u62C6\u5206\u7B2C\u4E8C\u5F00\u5173\uFF09";
            rowOpts.iconGlyph = L"\uE77F";
            rowOpts.mode = UIBase::Base03Mode::ReadOnly;
            rowOpts.trailingControl = buttons.back().Root();
            rows.push_back(UIBase::CreateBase03SettingsRow(snap, std::move(rowOpts)));

            UIBase::Base01GroupOptions grpOpts{};
            grpOpts.title = L"\u5171\u4EAB\u5F00\u5173\u72B6\u6001\uFF08\u53EA\u8BFB\uFF09";
            groups.push_back(UIBase::CreateBase01Group(snap, rows.back().Root(), std::move(grpOpts)));
            sharePolicyHost.Child(groups.back().Root());
        }

        // =====================================================================
        // 2. File-02 Armed Remote File Index Strip (hidden when not armed)
        // =====================================================================
        {
            SharedArmedIndexSinks sinks{ groups, buttons, readouts, notices };
            BuildArmedFileIndexHost(armedIndexHost, snap, armed, aliveFlag, callbacks.postCommand, sinks);
        }

        // =====================================================================
        // 3. File-05 / File-06 Parallel Transfer Queue & Guarded Task Rows
        // =====================================================================
        {
            StackPanel queueBody;
            queueBody.Orientation(Orientation::Vertical);
            queueBody.Spacing(10.0);

            // Queue summary readout (PausedOnly strictly says "已暂停", never "传输中")
            std::wstring qReason;
            if (queueSummary.totalCount > 0u)
            {
                qReason = L"\u8FDB\u884C\u4E2D " + std::to_wstring(queueSummary.activeCount)
                    + L" \u00B7 \u5DF2\u6682\u505C " + std::to_wstring(queueSummary.pausedCount)
                    + L" \u00B7 \u5DF2\u5B8C\u6210 " + std::to_wstring(queueSummary.completedCount);
                if (queueSummary.failedCount > 0u)
                {
                    qReason += L" \u00B7 \u5931\u8D25 " + std::to_wstring(queueSummary.failedCount);
                }
            }
            else
            {
                qReason = L"\u5F53\u524D\u65E0\u8DE8\u673A\u6587\u4EF6\u4F20\u8F93\u4EFB\u52A1\u3002";
            }

            UIBase::Base09ReadoutOptions qReadout{};
            qReadout.label = L"\u4F20\u8F93\u961F\u5217\u72B6\u6001";
            qReadout.value = BuildQueueSummaryTitle(queueSummary);
            qReadout.reason = qReason;
            qReadout.tone = BuildQueueSummaryTone(queueSummary);
            readouts.push_back(UIBase::CreateBase09StatusReadout(snap, std::move(qReadout)));
            queueBody.Children().Append(readouts.back().Root());

            if (!guardFeedbackText.empty())
            {
                UIBase::Base10NoticeOptions guardNote{};
                guardNote.kind = UIBase::Base10NoticeKind::Offline;
                guardNote.title = L"\u5DF2\u963B\u6B62\u8DE8\u4E3B\u673A/\u8FC7\u671F\u69FD\u4F4D\u64CD\u4F5C";
                guardNote.reason = guardFeedbackText;
                guardNote.actionLabel = L"\u77E5\u9053\u4E86";
                guardNote.onAction = [this, alive = aliveFlag] {
                    if (!alive || !*alive) return;
                    guardFeedbackText.clear();
                    Rebuild(true);
                };
                notices.push_back(UIBase::CreateBase10InlineNotice(snap, std::move(guardNote)));
                queueBody.Children().Append(notices.back().Root());
            }

            for (auto const& task : queueSummary.visibleRows)
            {
                Border taskCard;
                taskCard.Background(UIThemeWin::ToBrush(snap.tokens.Color("color.tile")));
                taskCard.BorderBrush(UIThemeWin::ToBrush(snap.tokens.Color("color.line")));
                taskCard.BorderThickness(UIThemeWin::ToThickness(1.0));
                taskCard.CornerRadius(UIThemeWin::ToCornerRadius(10.0));
                taskCard.Padding(UIThemeWin::ToThickness(12.0, 10.0, 12.0, 10.0));

                StackPanel taskStack;
                taskStack.Orientation(Orientation::Vertical);
                taskStack.Spacing(8.0);

                // Strictly flat Base-11 progress indicator (never embossed/shadowed)
                UIBase::Base11ProgressOptions progOpts{};
                progOpts.label = task.headline.empty() ? L"\u8DE8\u673A\u6587\u4EF6\u4F20\u8F93" : task.headline;
                progOpts.stage = MapToBase11Stage(task);
                if (task.totalBytes > 0u)
                {
                    progOpts.completed = static_cast<double>(task.bytesDone);
                    progOpts.total = static_cast<double>(task.totalBytes);
                }
                progOpts.detail = BuildTaskDetailText(task);
                progressBars.push_back(UIBase::CreateBase11ProgressIndicator(snap, std::move(progOpts)));
                taskStack.Children().Append(progressBars.back().Root());

                // Per-task guarded action buttons
                StackPanel btnRow;
                btnRow.Orientation(Orientation::Horizontal);
                btnRow.Spacing(6.0);

                uint32_t const slotId = task.slotId;
                std::wstring const peerId = task.peerHostId;
                uint64_t const gen = task.hostGeneration;

                if (task.CanPause())
                {
                    UIBase::Base02ButtonOptions b{};
                    b.label = L"\u6682\u505C"; // 暂停
                    b.variant = UIBase::Base02Variant::Outlined;
                    b.minHeight = 28.0;
                    b.accessibleName = L"\u6682\u505C\u6B64\u4F20\u8F93\u4EFB\u52A1";
                    b.onClick = [this, alive = aliveFlag, slotId, peerId, gen] {
                        if (!alive || !*alive) return;
                        DispatchGuardedTransferAction(P4::TransferActionKind::Pause, slotId, peerId, gen);
                    };
                    buttons.push_back(UIBase::CreateBase02ActionButton(snap, std::move(b)));
                    btnRow.Children().Append(buttons.back().Root());
                }

                if (task.CanResume())
                {
                    UIBase::Base02ButtonOptions b{};
                    b.label = L"\u7EE7\u7EED"; // 继续
                    b.variant = UIBase::Base02Variant::Prominent;
                    b.minHeight = 28.0;
                    b.accessibleName = L"\u7EE7\u7EED\u6B64\u4F20\u8F93\u4EFB\u52A1";
                    b.onClick = [this, alive = aliveFlag, slotId, peerId, gen] {
                        if (!alive || !*alive) return;
                        DispatchGuardedTransferAction(P4::TransferActionKind::Resume, slotId, peerId, gen);
                    };
                    buttons.push_back(UIBase::CreateBase02ActionButton(snap, std::move(b)));
                    btnRow.Children().Append(buttons.back().Root());
                }

                if (task.CanCancel())
                {
                    UIBase::Base02ButtonOptions b{};
                    b.label = L"\u53D6\u6D88"; // 取消
                    b.variant = UIBase::Base02Variant::Destructive;
                    b.minHeight = 28.0;
                    b.accessibleName = L"\u53D6\u6D88\u6B64\u4F20\u8F93\u4EFB\u52A1";
                    b.onClick = [this, alive = aliveFlag, slotId, peerId, gen] {
                        if (!alive || !*alive) return;
                        DispatchGuardedTransferAction(P4::TransferActionKind::Cancel, slotId, peerId, gen);
                    };
                    buttons.push_back(UIBase::CreateBase02ActionButton(snap, std::move(b)));
                    btnRow.Children().Append(buttons.back().Root());
                }

                // Reveal result ONLY when CanRevealResult() == true (phase == Completed, never during 100% Verifying!)
                if (task.CanRevealResult())
                {
                    UIBase::Base02ButtonOptions b{};
                    b.label = L"\u6253\u5F00\u5B9A\u4F4D"; // 打开定位
                    b.leadingGlyph = L"\uE8B7";
                    b.variant = UIBase::Base02Variant::Standard;
                    b.minHeight = 28.0;
                    b.accessibleName = L"\u5728\u8D44\u6E90\u7BA1\u7406\u5668\u4E2D\u5B9A\u4F4D\u4F20\u8F93\u7ED3\u679C";
                    b.onClick = [this, alive = aliveFlag, slotId, peerId, gen] {
                        if (!alive || !*alive) return;
                        DispatchGuardedTransferAction(P4::TransferActionKind::RevealResult, slotId, peerId, gen);
                    };
                    buttons.push_back(UIBase::CreateBase02ActionButton(snap, std::move(b)));
                    btnRow.Children().Append(buttons.back().Root());
                }

                if (task.CanDismiss())
                {
                    UIBase::Base02ButtonOptions b{};
                    b.label = L"\u6E05\u9664"; // 清除
                    b.variant = UIBase::Base02Variant::Outlined;
                    b.minHeight = 28.0;
                    b.accessibleName = L"\u6E05\u9664\u6B64\u5DF2\u7ED3\u675F\u4EFB\u52A1";
                    b.onClick = [this, alive = aliveFlag, slotId, peerId, gen] {
                        if (!alive || !*alive) return;
                        DispatchGuardedTransferAction(P4::TransferActionKind::Dismiss, slotId, peerId, gen);
                    };
                    buttons.push_back(UIBase::CreateBase02ActionButton(snap, std::move(b)));
                    btnRow.Children().Append(buttons.back().Root());
                }

                if (btnRow.Children().Size() > 0)
                {
                    taskStack.Children().Append(btnRow);
                }

                taskCard.Child(taskStack);
                queueBody.Children().Append(taskCard);
            }

            UIBase::Base01GroupOptions grpOpts{};
            grpOpts.title = L"\u5E76\u884C\u4F20\u8F93\u4EFB\u52A1\u961F\u5217"; // 并行传输任务队列
            grpOpts.subtitle = L"\u6240\u6709\u9010\u9879\u64CD\u4F5C\u5747\u7ECF\u4E3B\u673A\u4EE3\u9645\u4E0E\u69FD\u4F4D\u6821\u9A8C\uFF0C\u5173\u95ED\u60AC\u6D6E\u80F6\u56CA\u4E0D\u4F1A\u4E2D\u6B62\u540E\u53F0\u4F20\u8F93";
            groups.push_back(UIBase::CreateBase01Group(snap, queueBody, std::move(grpOpts)));
            transferQueueHost.Child(groups.back().Root());
        }

        // =====================================================================
        // 4. File-03 Default Receive Directory
        // =====================================================================
        {
            StackPanel trailing;
            trailing.Orientation(Orientation::Horizontal);
            trailing.Spacing(6.0);

            UIBase::Base02ButtonOptions pickBtn{};
            pickBtn.label = L"\u9009\u62E9\u76EE\u5F55"; // 选择目录
            pickBtn.variant = UIBase::Base02Variant::Standard;
            pickBtn.minHeight = 30.0;
            pickBtn.accessibleName = L"\u9009\u62E9\u9ED8\u8BA4\u63A5\u6536\u76EE\u5F55";
            pickBtn.onClick = [this, alive = aliveFlag] {
                if (!alive || !*alive) return;
                HWND owner = callbacks.ownerHwndProvider ? callbacks.ownerHwndProvider() : nullptr;
                std::wstring const current = Config::DefaultPasteDirectory();
                auto chosen = ClipboardAndFileSync::PickFolderDialog(owner, current);
                // Cancel keeps previous directory unchanged via PasteDirectoryModel::ApplySelection
                if (pasteDirModel.ApplySelection(chosen))
                {
                    Config::SetDefaultPasteDirectory(pasteDirModel.currentDirectory);
                    if (callbacks.postCommand)
                    {
                        callbacks.postCommand(TP::Command::ReloadClipboardSyncPrefs, 0);
                    }
                    Rebuild(true);
                }
            };
            buttons.push_back(UIBase::CreateBase02ActionButton(snap, std::move(pickBtn)));
            trailing.Children().Append(buttons.back().Root());

            UIBase::Base02ButtonOptions openBtn{};
            openBtn.label = L"\u6253\u5F00"; // 打开
            openBtn.leadingGlyph = L"\uE8B7";
            openBtn.variant = UIBase::Base02Variant::Outlined;
            openBtn.minHeight = 30.0;
            openBtn.accessibleName = L"\u5728\u8D44\u6E90\u7BA1\u7406\u5668\u4E2D\u6253\u5F00\u9ED8\u8BA4\u63A5\u6536\u76EE\u5F55";
            openBtn.onClick = [alive = aliveFlag] {
                if (!alive || !*alive) return;
                ClipboardAndFileSync::OpenFolderAndSelectPath(L"", Config::DefaultPasteDirectory());
            };
            buttons.push_back(UIBase::CreateBase02ActionButton(snap, std::move(openBtn)));
            trailing.Children().Append(buttons.back().Root());

            UIBase::Base03RowOptions dirRow{};
            dirRow.title = L"\u9ED8\u8BA4\u63A5\u6536\u76EE\u5F55"; // 默认接收目录
            dirRow.summary = pasteDirModel.currentDirectory.empty()
                ? L"\u672A\u8BBE\u7F6E"
                : pasteDirModel.currentDirectory;
            dirRow.iconGlyph = L"\uE8B7";
            dirRow.mode = UIBase::Base03Mode::ReadOnly;
            dirRow.trailingControl = trailing;
            rows.push_back(UIBase::CreateBase03SettingsRow(snap, std::move(dirRow)));

            UIBase::Base01GroupOptions dirGrp{};
            dirGrp.title = L"\u63A5\u6536\u4F4D\u7F6E"; // 接收位置
            dirGrp.subtitle = L"\u7528\u4E8E\u4E00\u952E\u7C98\u8D34\u81F3\u9ED8\u8BA4\u76EE\u5F55\uFF0C\u4EE5\u53CA\u8DE8\u673A\u62D6\u653E\u843D\u70B9\u4E0D\u53EF\u5199\u65F6\u7684\u81EA\u52A8\u56DE\u9000";
            groups.push_back(UIBase::CreateBase01Group(snap, rows.back().Root(), std::move(dirGrp)));
            receiveDirHost.Child(groups.back().Root());
        }

        // =====================================================================
        // 5. File-04 Cross-Device Drag-and-Drop Explanation (Read-Only)
        // =====================================================================
        {
            UIBase::Base03RowOptions dragRow{};
            dragRow.title = L"\u8DE8\u673A\u62D6\u653E\u72EC\u7ACB\u901A\u9053"; // 跨机拖放独立通道
            dragRow.summary = L"\u8DE8\u673A\u62D6\u653E\u4F7F\u7528\u72EC\u7ACB\u6388\u6743\u4EE4\u724C\uFF0C\u4E0D\u8986\u5199\u666E\u901A\u526A\u8D34\u677F\uFF1B\u82E5\u91CA\u653E\u5728\u975E\u6587\u4EF6\u7CFB\u7EDF\u7A97\u53E3\uFF0C\u5C06\u81EA\u52A8\u56DE\u9000\u4FDD\u5B58\u81F3\u9ED8\u8BA4\u63A5\u6536\u76EE\u5F55\u5E76\u7ED9\u51FA\u63D0\u793A\u3002";
            dragRow.iconGlyph = L"\uE8B0";
            dragRow.mode = UIBase::Base03Mode::ReadOnly;
            rows.push_back(UIBase::CreateBase03SettingsRow(snap, std::move(dragRow)));

            UIBase::Base01GroupOptions dragGrp{};
            dragGrp.title = L"\u8DE8\u673A\u62D6\u653E\u8BF4\u660E";
            groups.push_back(UIBase::CreateBase01Group(snap, rows.back().Root(), std::move(dragGrp)));
            dragDropGuideHost.Child(groups.back().Root());
        }
    }

    void ApplyTheme()
    {
        Rebuild(true);
    }
};

UIP4FilesPage::UIP4FilesPage(
    TrayProtocol::Snapshot const& state,
    UIP3ThemeRuntime& themeRuntime,
    Callbacks callbacks)
    : m_impl(std::make_unique<Impl>(state, themeRuntime, std::move(callbacks), m_alive))
{
    m_root = StackPanel();
    m_root.Orientation(Orientation::Vertical);
    m_root.Spacing(14.0);
    m_impl->BuildRoot(m_root);
}

UIP4FilesPage::~UIP4FilesPage()
{
    if (m_alive) *m_alive = false;
}

void UIP4FilesPage::Present(bool force)
{
    if (!m_impl) return;
    m_impl->Rebuild(force);
}

void UIP4FilesPage::ApplyThemeVisuals()
{
    if (!m_impl) return;
    m_impl->ApplyTheme();
}
