#pragma once

// MiDisplay C++20 RAII Bridge for `md_control_*` C99 ABI (`core-rs/include/midisplay_core.h`).
//
// Zero Win32 header dependency so it compiles and unit-tests cleanly under BOTH
// Windows MSVC (/std:c++20 /MD linking midisplay_core.lib) and macOS clang++ (-std=c++20).

#include "ControlRpcDispatcher.h"
#include "LegacyRegistryExporter.h"
#include "PeerProtocol.h"
#include "midisplay_core.h"

#include <cstring>
#include <optional>
#include <string>
#include <string_view>

namespace MiDisplay
{
    // RAII owner for a Rust-allocated `MdByteSlice`; always frees via `md_core_free_slice`.
    class ScopedMdByteSlice
    {
    public:
        ScopedMdByteSlice() = default;
        explicit ScopedMdByteSlice(MdByteSlice slice) noexcept : m_slice(slice) {}
        ~ScopedMdByteSlice()
        {
            Reset();
        }

        ScopedMdByteSlice(ScopedMdByteSlice const&) = delete;
        ScopedMdByteSlice& operator=(ScopedMdByteSlice const&) = delete;

        ScopedMdByteSlice(ScopedMdByteSlice&& other) noexcept : m_slice(other.m_slice)
        {
            other.m_slice = {};
        }

        ScopedMdByteSlice& operator=(ScopedMdByteSlice&& other) noexcept
        {
            if (this != &other)
            {
                Reset();
                m_slice = other.m_slice;
                other.m_slice = {};
            }
            return *this;
        }

        MdByteSlice* OutPtr() noexcept
        {
            Reset();
            return &m_slice;
        }

        void Reset() noexcept
        {
            if (m_slice.ptr != nullptr || m_slice.cap != 0u)
            {
                md_core_free_slice(m_slice);
                m_slice = {};
            }
        }

        std::string_view View() const noexcept
        {
            if (m_slice.ptr == nullptr || m_slice.len == 0u) return {};
            return std::string_view(reinterpret_cast<char const*>(m_slice.ptr), m_slice.len);
        }

        std::string ToString() const
        {
            auto const sv = View();
            return std::string(sv.data(), sv.size());
        }

        bool Empty() const noexcept { return m_slice.ptr == nullptr || m_slice.len == 0u; }

    private:
        MdByteSlice m_slice{};
    };

    struct ControlPathsInfo
    {
        std::string configFile;
        std::string stateFile;
        std::string secretsFile;
        std::string controlEndpoint;
        std::string agentEndpoint;
        std::string configDirHash8;
        bool isolated{ false };
    };

    // Engine-to-GUI directive delivery helper (`md_control_send_ui_directive`) &
    // GUI session status query (`md_control_ui_status_json`) live on `RustControlHost`.

    // Helper implementing the exact `MdControlRpcDispatchFn` return convention:
    //   0 -> `outResponseJson` holds JSON-RPC result value
    //   1 -> `outResponseJson` holds full JSON-RPC error object {"code", "message", "data": {"code", ...}}
    //  <0 -> negative JSON-RPC error code
    inline int32_t DispatchMethodToMdByteSlice(
        ControlRpc::ControlRpcDispatcher& dispatcher,
        uint8_t channel,
        uint8_t effectiveActor,
        uint32_t peerPid,
        std::string_view method,
        std::string_view paramsJson,
        MdByteSlice* outResponseJson)
    {
        ControlRpc::RequestContext ctx{};
        ctx.channel = (channel == MD_CONTROL_CHANNEL_AGENT)
            ? ControlRpc::ChannelKind::Agent
            : ControlRpc::ChannelKind::Control;
        ctx.clientPid = peerPid;
        ctx.effectiveActor = (ctx.channel == ControlRpc::ChannelKind::Agent || effectiveActor == MD_CONTROL_ACTOR_AGENT)
            ? ControlRpc::ActorKind::AiAgent
            : ControlRpc::ActorKind::Human;

        auto res = dispatcher.DispatchMethod(method, paramsJson, ctx);
        if (outResponseJson != nullptr && !res.json.empty())
        {
            MdStatus const st = md_control_alloc_slice(
                reinterpret_cast<uint8_t const*>(res.json.data()),
                res.json.size(),
                outResponseJson);
            if (st != MD_OK)
            {
                return ControlRpc::kErrInternalError;
            }
        }
        return res.ok ? 0 : 1;
    }

    // RAII wrapper for `MdControlHost*` owning 3-tier storage + dual-channel IPC server.
    class RustControlHost
    {
    public:
        struct Options
        {
            std::string configDirOverrideUtf8;
            std::string engineVersionUtf8;
            std::string hostIdUtf8;
            bool headlessMode{ false };
            bool enableFileWatcher{ true };
            void* userData{ nullptr };
            MdControlRpcDispatchFn onRpcDispatch{ nullptr };
            MdControlConfigReloadFn onConfigReload{ nullptr };
            MdLogFn onLog{ nullptr };
        };

        RustControlHost() = default;
        ~RustControlHost()
        {
            Destroy();
        }

        RustControlHost(RustControlHost const&) = delete;
        RustControlHost& operator=(RustControlHost const&) = delete;

        RustControlHost(RustControlHost&& other) noexcept : m_host(other.m_host)
        {
            other.m_host = nullptr;
        }

        RustControlHost& operator=(RustControlHost&& other) noexcept
        {
            if (this != &other)
            {
                Destroy();
                m_host = other.m_host;
                other.m_host = nullptr;
            }
            return *this;
        }

        static std::optional<RustControlHost> Create(Options const& opt, MdStatus* outStatus = nullptr)
        {
            MdControlHostConfig cfg{};
            cfg.abi_version = MD_CORE_ABI_VERSION;
            cfg.config_dir_override_utf8 = opt.configDirOverrideUtf8.empty() ? nullptr : opt.configDirOverrideUtf8.c_str();
            cfg.engine_version_utf8 = opt.engineVersionUtf8.empty() ? nullptr : opt.engineVersionUtf8.c_str();
            cfg.host_id_utf8 = opt.hostIdUtf8.empty() ? nullptr : opt.hostIdUtf8.c_str();
            cfg.headless_mode = opt.headlessMode ? 1u : 0u;
            cfg.enable_file_watcher = opt.enableFileWatcher ? 1u : 0u;
            cfg.user_data = opt.userData;
            cfg.on_rpc_dispatch = opt.onRpcDispatch;
            cfg.on_config_reload = opt.onConfigReload;
            cfg.on_log = opt.onLog;

            MdControlHost* raw = nullptr;
            MdStatus const st = md_control_create(&cfg, &raw);
            if (outStatus) *outStatus = st;
            if (st != MD_OK || raw == nullptr)
            {
                return std::nullopt;
            }
            RustControlHost wrapper;
            wrapper.m_host = raw;
            return wrapper;
        }

        void Destroy() noexcept
        {
            if (m_host != nullptr)
            {
                (void)md_control_stop_ipc(m_host);
                md_control_destroy(m_host);
                m_host = nullptr;
            }
        }

        bool IsValid() const noexcept { return m_host != nullptr; }
        MdControlHost* Raw() const noexcept { return m_host; }

        MdStatus StartIpc() const noexcept
        {
            return m_host ? md_control_start_ipc(m_host) : MD_ERR_NOT_INITIALIZED;
        }

        MdStatus StopIpc() const noexcept
        {
            return m_host ? md_control_stop_ipc(m_host) : MD_OK;
        }

        MdStatus ConfigFlush() const noexcept
        {
            return m_host ? md_control_config_flush(m_host) : MD_ERR_NOT_INITIALIZED;
        }

        std::optional<ControlPathsInfo> GetPaths() const
        {
            if (!m_host) return std::nullopt;
            ScopedMdByteSlice slice;
            if (md_control_get_paths_json(m_host, slice.OutPtr()) != MD_OK) return std::nullopt;
            auto parsed = PeerProtocol::Json::Parse(slice.View());
            if (!parsed || !parsed->IsObject()) return std::nullopt;

            ControlPathsInfo info{};
            if (auto const* v = parsed->Get("config_file")) info.configFile = v->AsString();
            if (auto const* v = parsed->Get("state_file")) info.stateFile = v->AsString();
            if (auto const* v = parsed->Get("secrets_file")) info.secretsFile = v->AsString();
            if (auto const* v = parsed->Get("control_endpoint")) info.controlEndpoint = v->AsString();
            if (auto const* v = parsed->Get("agent_endpoint")) info.agentEndpoint = v->AsString();
            if (auto const* v = parsed->Get("hash8"); v && v->IsString())
            {
                info.configDirHash8 = v->AsString();
            }
            else if (auto const* v2 = parsed->Get("config_dir_hash8"); v2 && v2->IsString())
            {
                info.configDirHash8 = v2->AsString();
            }
            if (auto const* v = parsed->Get("isolated")) info.isolated = v->AsBool();
            return info;
        }

        MdStatus BroadcastEvent(
            std::string_view topic,
            std::string_view kind,
            bool structural,
            std::string_view payloadJson,
            uint64_t* outSeq = nullptr) const
        {
            if (!m_host) return MD_ERR_NOT_INITIALIZED;
            std::string const topicZ(topic);
            std::string const kindZ(kind);
            return md_control_broadcast_event(
                m_host,
                topicZ.c_str(),
                kindZ.c_str(),
                structural ? 1u : 0u,
                reinterpret_cast<uint8_t const*>(payloadJson.data()),
                payloadJson.size(),
                outSeq);
        }

        std::optional<std::string> ConfigGetJson(std::optional<std::string_view> key = std::nullopt) const
        {
            if (!m_host) return std::nullopt;
            ScopedMdByteSlice slice;
            std::string keyZ;
            char const* keyPtr = nullptr;
            if (key.has_value() && !key->empty())
            {
                keyZ.assign(key->data(), key->size());
                keyPtr = keyZ.c_str();
            }
            if (md_control_config_get_json(m_host, keyPtr, slice.OutPtr()) != MD_OK)
            {
                return std::nullopt;
            }
            return slice.ToString();
        }

        std::optional<std::string> ConfigSetJson(
            std::string_view entriesJson,
            bool dryRun = false,
            MdStatus* outStatus = nullptr) const
        {
            if (!m_host)
            {
                if (outStatus) *outStatus = MD_ERR_NOT_INITIALIZED;
                return std::nullopt;
            }
            ScopedMdByteSlice slice;
            MdStatus const st = md_control_config_set_json(
                m_host,
                reinterpret_cast<uint8_t const*>(entriesJson.data()),
                entriesJson.size(),
                dryRun ? 1u : 0u,
                slice.OutPtr());
            if (outStatus) *outStatus = st;
            if (st != MD_OK) return std::nullopt;
            return slice.ToString();
        }

        std::optional<std::string> ConfigUnsetJson(
            std::string_view keysJson,
            MdStatus* outStatus = nullptr) const
        {
            if (!m_host)
            {
                if (outStatus) *outStatus = MD_ERR_NOT_INITIALIZED;
                return std::nullopt;
            }
            ScopedMdByteSlice slice;
            MdStatus const st = md_control_config_unset_json(
                m_host,
                reinterpret_cast<uint8_t const*>(keysJson.data()),
                keysJson.size(),
                slice.OutPtr());
            if (outStatus) *outStatus = st;
            if (st != MD_OK) return std::nullopt;
            return slice.ToString();
        }

        static std::optional<std::string> ConfigValidateToml(
            std::string_view tomlText,
            MdStatus* outStatus = nullptr)
        {
            ScopedMdByteSlice slice;
            MdStatus const st = md_control_config_validate_toml(
                reinterpret_cast<uint8_t const*>(tomlText.data()),
                tomlText.size(),
                slice.OutPtr());
            if (outStatus) *outStatus = st;
            if (slice.Empty()) return std::nullopt;
            return slice.ToString();
        }

        std::optional<std::string> ConfigReload(MdStatus* outStatus = nullptr) const
        {
            if (!m_host)
            {
                if (outStatus) *outStatus = MD_ERR_NOT_INITIALIZED;
                return std::nullopt;
            }
            ScopedMdByteSlice slice;
            MdStatus const st = md_control_config_reload(m_host, slice.OutPtr());
            if (outStatus) *outStatus = st;
            if (st != MD_OK) return std::nullopt;
            return slice.ToString();
        }

        std::optional<std::string> MigrateLegacyWindowsJson(
            std::string_view legacyJson,
            bool checkOnly,
            bool force,
            MdStatus* outStatus = nullptr) const
        {
            if (!m_host)
            {
                if (outStatus) *outStatus = MD_ERR_NOT_INITIALIZED;
                return std::nullopt;
            }
            ScopedMdByteSlice slice;
            MdStatus const st = md_control_config_migrate_legacy_json(
                m_host,
                "windows_registry",
                reinterpret_cast<uint8_t const*>(legacyJson.data()),
                legacyJson.size(),
                checkOnly ? 1u : 0u,
                force ? 1u : 0u,
                slice.OutPtr());
            if (outStatus) *outStatus = st;
            if (st != MD_OK) return std::nullopt;
            return slice.ToString();
        }

        std::optional<std::string> StateGetJson(MdStatus* outStatus = nullptr) const
        {
            if (!m_host)
            {
                if (outStatus) *outStatus = MD_ERR_NOT_INITIALIZED;
                return std::nullopt;
            }
            ScopedMdByteSlice slice;
            MdStatus const st = md_control_state_get_json(m_host, slice.OutPtr());
            if (outStatus) *outStatus = st;
            if (st != MD_OK || slice.Empty()) return std::nullopt;
            return slice.ToString();
        }

        MdStatus StateMergeJson(std::string_view patchJson) const noexcept
        {
            if (!m_host || patchJson.empty()) return MD_ERR_NOT_INITIALIZED;
            return md_control_state_merge_json(
                m_host,
                reinterpret_cast<uint8_t const*>(patchJson.data()),
                patchJson.size());
        }

        std::optional<std::string> GetBleToken(std::string const& monitorId) const
        {
            if (!m_host || monitorId.empty()) return std::nullopt;
            ScopedMdByteSlice slice;
            if (md_control_secrets_get_ble_token(m_host, monitorId.c_str(), slice.OutPtr()) != MD_OK)
            {
                return std::nullopt;
            }
            if (slice.Empty()) return std::nullopt;
            return slice.ToString();
        }

        bool SetBleToken(std::string const& monitorId, std::string const& token) const
        {
            if (!m_host || monitorId.empty()) return false;
            return md_control_secrets_set_ble_token(
                m_host,
                monitorId.c_str(),
                token.empty() ? nullptr : token.c_str()) == MD_OK;
        }

        std::optional<std::string> GetUiStatusJson(MdStatus* outStatus = nullptr) const
        {
            if (!m_host)
            {
                if (outStatus) *outStatus = MD_ERR_NOT_INITIALIZED;
                return std::nullopt;
            }
            ScopedMdByteSlice slice;
            MdStatus const st = md_control_ui_status_json(m_host, slice.OutPtr());
            if (outStatus) *outStatus = st;
            if (st != MD_OK || slice.Empty()) return std::nullopt;
            return slice.ToString();
        }

        std::optional<ControlRpc::UiStatusInfo> GetUiStatus() const
        {
            auto raw = GetUiStatusJson();
            if (!raw) return std::nullopt;
            auto parsed = PeerProtocol::Json::Parse(*raw);
            if (!parsed || !parsed->IsObject()) return std::nullopt;

            ControlRpc::UiStatusInfo info{};
            if (auto const* v = parsed->Get("connected"); v && v->IsBool())
                info.connected = v->AsBool();
            if (auto const* v = parsed->Get("active_page"); v && v->IsString())
                info.activePage = v->AsString();
            if (auto const* v = parsed->Get("open_windows"); v && v->IsArray())
            {
                for (auto const& item : *v->AsArray())
                {
                    if (item.IsString()) info.openWindows.push_back(item.AsString());
                }
            }
            if (auto const* v = parsed->Get("clients"); v && v->IsArray())
            {
                for (auto const& item : *v->AsArray())
                {
                    if (!item.IsObject()) continue;
                    ControlRpc::UiClientItem client{};
                    if (auto const* pid = item.Get("pid"); pid && pid->IsInt())
                        client.pid = static_cast<uint32_t>(std::max<int64_t>(0, pid->AsInt64(0)));
                    if (auto const* ver = item.Get("client_version"); ver && ver->IsString())
                        client.clientVersion = ver->AsString();
                    if (auto const* ap = item.Get("active_page"); ap && ap->IsString())
                        client.activePage = ap->AsString();
                    if (auto const* ow = item.Get("open_windows"); ow && ow->IsArray())
                    {
                        for (auto const& w : *ow->AsArray())
                        {
                            if (w.IsString()) client.openWindows.push_back(w.AsString());
                        }
                    }
                    if (info.pid == 0u && client.pid != 0u) info.pid = client.pid;
                    info.clients.push_back(std::move(client));
                }
            }
            return info;
        }

        MdStatus SendUiDirective(
            std::string_view action,
            std::string_view paramsJson = "{}",
            std::string* outResultJson = nullptr) const
        {
            if (!m_host || action.empty()) return MD_ERR_NOT_INITIALIZED;
            std::string const actionZ(action);
            std::string_view const body = paramsJson.empty() ? std::string_view("{}") : paramsJson;
            ScopedMdByteSlice slice;
            MdStatus const st = md_control_send_ui_directive(
                m_host,
                actionZ.c_str(),
                reinterpret_cast<uint8_t const*>(body.data()),
                body.size(),
                slice.OutPtr());
            if (outResultJson)
            {
                *outResultJson = slice.ToString();
            }
            return st;
        }

    private:
        MdControlHost* m_host{ nullptr };
    };
} // namespace MiDisplay
