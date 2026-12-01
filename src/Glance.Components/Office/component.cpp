#include "pch.h"
#include "../Common/preview_cancellation.h"

#include "glance/contracts/component_api.h"
#include "office_availability.h"
#include "../Common/component_text.h"
#include "../../version.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cwchar>
#include <filesystem>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace
{
    using namespace glance::contracts::components;

    constexpr wchar_t display_name_key[] = L"Component.DisplayName";
    constexpr wchar_t status_available_key[] = L"Status.Available";
    constexpr wchar_t status_unavailable_key[] = L"Status.Unavailable";
    constexpr wchar_t status_partial_key[] = L"Status.Partial";
    constexpr wchar_t loading_key[] = L"Preview.Loading";
    constexpr wchar_t protected_source_notice_key[] =
        L"Preview.ProtectedSourceNotice";

    const WebViewRuntimeApi* webview_runtime{};
    std::mutex preview_lease_mutex;
    std::unordered_map<std::uint64_t, std::filesystem::path> preview_leases;
    std::atomic_uint64_t next_preview_lease{ 1 };

    bool webview_available() noexcept
    {
        return webview_runtime && webview_runtime->is_available();
    }

    std::filesystem::path component_directory() noexcept
    {
        HMODULE module{};
        if (!GetModuleHandleExW(
                GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                    GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                reinterpret_cast<LPCWSTR>(&component_directory),
                &module))
        {
            return {};
        }
        std::wstring path(32768, L'\0');
        const DWORD length = GetModuleFileNameW(
            module,
            path.data(),
            static_cast<DWORD>(path.size()));
        if (length == 0 || length >= path.size())
        {
            return {};
        }
        path.resize(length);
        return std::filesystem::path(path).parent_path();
    }

    BOOL WINAPI query_host(PreviewHostProtocol protocol, RendererHostDescriptor* descriptor) noexcept
    {
        if (protocol != PreviewHostProtocol::native_document)
            return FALSE;
        if (descriptor == nullptr ||
            descriptor->size < sizeof(RendererHostDescriptor))
        {
            return FALSE;
        }
        std::error_code error;
        if (!std::filesystem::is_regular_file(
                component_directory() / L"Glance.OfficeHost.exe",
                error))
        {
            return FALSE;
        }
        RendererHostDescriptor result;
        wcscpy_s(result.host_executable, L"Glance.OfficeHost.exe");
        *descriptor = result;
        return TRUE;
    }

    const HostRendererApi native_preview_api{
        .query_host = query_host };

    bool is_protected_source(const std::filesystem::path& source) noexcept
    {
        try
        {
            const auto zone_path = source.wstring() + L":Zone.Identifier";
            const auto zone = GetPrivateProfileIntW(
                L"ZoneTransfer",
                L"ZoneId",
                0,
                zone_path.c_str());
            return zone >= 3;
        }
        catch (...)
        {
            return false;
        }
    }

    std::pair<std::filesystem::path, std::uint64_t> create_preview_copy(
        const std::filesystem::path& source)
    {
        std::error_code error;
        const auto token = next_preview_lease.fetch_add(1, std::memory_order_relaxed);
        const auto directory = std::filesystem::temp_directory_path() /
            L"Glance" / L"OfficePreview" /
            (std::to_wstring(GetCurrentProcessId()) + L"-" +
             std::to_wstring(GetTickCount64()) + L"-" + std::to_wstring(token));
        std::filesystem::create_directories(directory, error);
        if (error)
        {
            return {};
        }
        const auto destination = directory / (L"preview" + source.extension().wstring());
        const auto progress = [](LARGE_INTEGER, LARGE_INTEGER, LARGE_INTEGER, LARGE_INTEGER,
            DWORD, DWORD, HANDLE, HANDLE, LPVOID) -> DWORD {
            return glance::components::preview_cancelled() ? PROGRESS_CANCEL : PROGRESS_CONTINUE;
        };
        if (!CopyFileExW(source.c_str(), destination.c_str(), progress, nullptr, nullptr, 0))
        {
            std::filesystem::remove_all(directory, error);
            return {};
        }
        const auto copied_zone = destination.wstring() + L":Zone.Identifier";
        static_cast<void>(DeleteFileW(copied_zone.c_str()));
        {
            std::scoped_lock lock(preview_lease_mutex);
            preview_leases.emplace(token, directory);
        }
        return { destination, token };
    }

    BOOL WINAPI initialize(
        const ComponentRegistrar* registrar,
        ComponentRegistration* registration) noexcept
    {
        if (registrar == nullptr ||
            registrar->size < sizeof(ComponentRegistrar) ||
            registrar->register_extension == nullptr ||
            registrar->register_renderer == nullptr ||
            registration == nullptr ||
            registration->size < sizeof(ComponentRegistration))
        {
            return FALSE;
        }

        void* service{};
        if (registrar->query_host_interface &&
            registrar->query_host_interface(&webview_runtime_api_id, webview_runtime_api_version, &service) && service)
        {
            const auto* runtime = static_cast<const WebViewRuntimeApi*>(service);
            if (runtime->size >= sizeof(WebViewRuntimeApi) &&
                runtime->version >= webview_runtime_api_version && runtime->is_available)
            {
                webview_runtime = runtime;
            }
        }
        glance::office::initialize_preview_availability(component_directory());
        for (const auto& format : glance::office::preview_formats)
        {
            if (!registrar->register_extension(registrar->context, format.extension, GalleryMediaKind::none))
            {
                return FALSE;
            }
        }
        if (!registrar->register_renderer(
                registrar->context,
                PreviewContentKind::document,
                PreviewContentFormat::native_surface,
                &host_renderer_api_id,
                host_renderer_api_version))
        {
            return FALSE;
        }

        ComponentRegistration result;
        wcscpy_s(result.component_id, L"office");
        wcscpy_s(result.target_app_version, GLANCE_VERSION_WSTRING);
        wcscpy_s(result.resource_path, L"resources.pri");
        result.preferred_kind = PreviewContentKind::document;
        result.preferred_format = PreviewContentFormat::native_surface;
        *registration = result;
        return TRUE;
    }

    BOOL WINAPI query_status(ComponentStatusResult* result) noexcept
    {
        if (result == nullptr || result->size < sizeof(ComponentStatusResult))
        {
            return FALSE;
        }

        const auto availability = glance::office::preview_availability(webview_available());
        ComponentStatusResult status;
        for (std::size_t index = 0; index < glance::office::preview_formats.size(); ++index)
        {
            if (availability.supports(index)) status.capability_mask |= 1ULL << index;
        }
        const auto mask = status.capability_mask;
        status.severity = mask == glance::office::all_preview_formats
            ? HealthSeverity::healthy
            : HealthSeverity::warning;
        if (!glance::components::copy_resource_key(
                display_name_key,
                status.display_name_key))
        {
            return FALSE;
        }
        const wchar_t* detail_key = mask == glance::office::all_preview_formats
            ? status_available_key
            : mask == 0 ? status_unavailable_key : status_partial_key;
        std::size_t detail_length{};
        status.detail_key_count = 0;
        const auto append_detail = [&status, &detail_length](std::wstring_view key) noexcept {
            if (detail_length + key.size() >= std::size(status.detail_key)) return false;
            std::ranges::copy(key, status.detail_key + detail_length);
            detail_length += key.size() + 1;
            ++status.detail_key_count;
            return true;
        };
        if (!append_detail(detail_key)) return FALSE;
        bool modern_format_missing{};
        for (std::size_t index = 0; index < glance::office::preview_formats.size(); ++index)
        {
            if (availability.supports(index)) continue;
            const auto& format = glance::office::preview_formats[index];
            if (!append_detail(format.missing_handler_key)) return FALSE;
            modern_format_missing |= format.supports_web_preview;
        }
        if (modern_format_missing)
        {
            if (!availability.webview_runtime && !append_detail(L"Status.NoWebView")) return FALSE;
            if (!availability.web_resources && !append_detail(L"Status.NoWebResources")) return FALSE;
        }
        *result = status;
        return TRUE;
    }

    BOOL WINAPI query_loading_text(
        const wchar_t* path,
        ComponentLoadingTextResult* result) noexcept
    {
        if (path == nullptr || result == nullptr ||
            result->size < sizeof(ComponentLoadingTextResult))
        {
            return FALSE;
        }
        ComponentLoadingTextResult loading;
        if (!glance::components::copy_resource_key(loading_key, loading.key))
        {
            return FALSE;
        }
        *result = loading;
        return TRUE;
    }

    BOOL WINAPI can_preview(const wchar_t* path) noexcept
    {
        return path != nullptr && glance::office::preview_available(path, webview_available());
    }

    PrepareStatus prepare_preview_impl(
        const wchar_t* path,
        PreparedPreview* preview) noexcept
    {
        if (path == nullptr || preview == nullptr ||
            preview->size < sizeof(PreparedPreview))
        {
            return PrepareStatus::failed;
        }
        try
        {
            const std::filesystem::path source(path);
            std::error_code error;
            if (!source.is_absolute() ||
                !std::filesystem::is_regular_file(source, error) ||
                !can_preview(path))
            {
                return PrepareStatus::unavailable;
            }
            const bool protected_source = is_protected_source(source);
            auto output = source;
            std::uint64_t lease_token{};
            if (protected_source)
            {
                auto prepared_copy = create_preview_copy(source);
                output = std::move(prepared_copy.first);
                lease_token = prepared_copy.second;
                if (output.empty())
                {
                    return PrepareStatus::failed;
                }
            }
            const auto output_value = output.wstring();
            if (output_value.size() + 1 > preview_path_capacity)
            {
                if (lease_token != 0)
                {
                    std::filesystem::path directory;
                    {
                        std::scoped_lock lock(preview_lease_mutex);
                        const auto lease = preview_leases.find(lease_token);
                        if (lease != preview_leases.end())
                        {
                            directory = std::move(lease->second);
                            preview_leases.erase(lease);
                        }
                    }
                    std::filesystem::remove_all(directory, error);
                }
                return PrepareStatus::failed;
            }
            PreparedPreview prepared;
            prepared.kind = PreviewContentKind::document;
            prepared.format = PreviewContentFormat::native_surface;
            prepared.lease_token = lease_token;
            std::copy(output_value.begin(), output_value.end(), prepared.path);
            prepared.path[output_value.size()] = L'\0';
            if (protected_source)
            {
                prepared.notice.severity = PreviewNoticeSeverity::warning;
                prepared.notice.duration_ms = 1000;
                glance::components::copy_resource_key(protected_source_notice_key, prepared.notice.text_key);
            }
            *preview = prepared;
            return PrepareStatus::success;
        }
        catch (...)
        {
            return PrepareStatus::failed;
        }
    }

    PrepareStatus WINAPI prepare_preview(
        const wchar_t* path,
        PreparedPreview* preview) noexcept
    {
        return prepare_preview_impl(path, preview);
    }

    void WINAPI release_preview(std::uint64_t token) noexcept
    {
        std::filesystem::path directory;
        {
            std::scoped_lock lock(preview_lease_mutex);
            const auto lease = preview_leases.find(token);
            if (lease != preview_leases.end())
            {
                directory = std::move(lease->second);
                preview_leases.erase(lease);
            }
        }
        if (!directory.empty())
        {
            std::error_code error;
            std::filesystem::remove_all(directory, error);
        }
    }

    BOOL WINAPI query_interface(
        const GUID* interface_id,
        std::uint32_t minimum_version,
        void** interface_pointer) noexcept
    {
        if (glance::components::query_metadata_interface(interface_id, minimum_version, interface_pointer)) return TRUE;
        if (interface_id == nullptr || interface_pointer == nullptr)
        {
            return FALSE;
        }
        *interface_pointer = nullptr;
        if (IsEqualGUID(*interface_id, host_renderer_api_id) &&
            minimum_version <= host_renderer_api_version)
        {
            *interface_pointer = const_cast<HostRendererApi*>(
                &native_preview_api);
            return TRUE;
        }
        return FALSE;
    }

    void WINAPI shutdown() noexcept
    {
        std::vector<std::filesystem::path> directories;
        {
            std::scoped_lock lock(preview_lease_mutex);
            directories.reserve(preview_leases.size());
            for (auto& entry : preview_leases)
            {
                directories.push_back(std::move(entry.second));
            }
            preview_leases.clear();
        }
        for (const auto& directory : directories)
        {
            std::error_code error;
            std::filesystem::remove_all(directory, error);
        }
    }
}

extern "C" __declspec(dllexport) BOOL WINAPI GlanceComponentGetApi(
    std::uint32_t host_abi,
    glance::contracts::components::ComponentApi* api) noexcept
{
    using namespace glance::contracts::components;
    if (host_abi != abi_version || api == nullptr ||
        api->size < sizeof(ComponentApi))
    {
        return FALSE;
    }
    ComponentApi result;
    result.initialize = initialize;
    result.query_status = query_status;
    result.query_loading_text = query_loading_text;
    result.can_preview = can_preview;
    result.can_preview_as = glance::components::can_preview_as<can_preview>;
    result.prepare_preview = glance::components::prepare_preview_callback<prepare_preview>;
    result.release_preview = release_preview;
    result.query_interface = query_interface;
    result.shutdown = shutdown;
    *api = result;
    return TRUE;
}
