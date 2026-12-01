#include "pch.h"
#include "office_availability.h"
#include "../Common/preview_cancellation.h"

#include <objbase.h>

#include <array>
#include <cwchar>
#include <mutex>
#include <string>

namespace
{
    std::once_flag initialization_flag;
    glance::office::PreviewAvailability detected_availability{};

    bool read_default_value(std::wstring_view subkey, REGSAM view, std::wstring& value)
    {
        HKEY key{};
        if (RegOpenKeyExW(
                HKEY_CLASSES_ROOT,
                std::wstring(subkey).c_str(),
                0,
                KEY_QUERY_VALUE | view,
                &key) != ERROR_SUCCESS)
        {
            return false;
        }

        std::array<wchar_t, 1024> buffer{};
        DWORD type{};
        DWORD size = static_cast<DWORD>(buffer.size() * sizeof(wchar_t));
        const LSTATUS status = RegQueryValueExW(
            key,
            nullptr,
            nullptr,
            &type,
            reinterpret_cast<BYTE*>(buffer.data()),
            &size);
        RegCloseKey(key);
        if (status != ERROR_SUCCESS ||
            (type != REG_SZ && type != REG_EXPAND_SZ) ||
            size <= sizeof(wchar_t))
        {
            return false;
        }

        buffer.back() = L'\0';
        value.assign(buffer.data());
        return !value.empty();
    }

    bool preview_handler_registered(std::wstring_view extension)
    {
        std::wstring class_id;
        constexpr std::wstring_view preview_handler_key =
            L"\\shellex\\{8895b1c6-b41f-4c1c-a562-0d564250836f}";
        if (!read_default_value(
                std::wstring(extension) + std::wstring(preview_handler_key),
                KEY_WOW64_64KEY,
                class_id))
        {
            std::wstring programmatic_id;
            if (!read_default_value(extension, KEY_WOW64_64KEY, programmatic_id) ||
                !read_default_value(
                    programmatic_id + std::wstring(preview_handler_key),
                    KEY_WOW64_64KEY,
                    class_id))
            {
                return false;
            }
        }
        CLSID parsed{};
        return SUCCEEDED(CLSIDFromString(class_id.c_str(), &parsed));
    }
}

namespace glance::office
{
    void initialize_preview_availability(const std::filesystem::path& directory) noexcept
    {
        try
        {
            std::call_once(initialization_flag, [&directory] {
                PreviewAvailability availability{};
                for (std::size_t index = 0; index < preview_formats.size(); ++index)
                {
                    availability.registered_handlers[index] =
                        preview_handler_registered(preview_formats[index].extension);
                }
                std::error_code error;
                availability.web_resources = !directory.empty() &&
                    std::filesystem::is_regular_file(directory / L"web" / L"index.html", error);
                detected_availability = availability;
            });
        }
        catch (...)
        {
        }
    }

    PreviewAvailability preview_availability(bool webview_available) noexcept
    {
        auto availability = detected_availability;
        availability.webview_runtime = webview_available;
        return availability;
    }

    bool preview_available(std::wstring_view path, bool webview_available) noexcept
    {
        try
        {
            const auto extension = glance::components::preview_extension(std::filesystem::path(path));
            for (std::size_t index = 0; index < preview_formats.size(); ++index)
            {
                if (_wcsicmp(extension.c_str(), preview_formats[index].extension) == 0)
                {
                    return preview_availability(webview_available).supports(index);
                }
            }
        }
        catch (...)
        {
        }
        return false;
    }
}
