#include "pch.h"
#include "glance/contracts/storage.h"
#include "window_preferences.h"
#include "public_settings.h"

#include <algorithm>
#include <cwctype>
#include <vector>

namespace
{
    const glance::app::RegisterPublicSettings public_settings{
        { L"Window/DefaultWidth", L"integer", L"720", 480, 7680, L"", L"next_preview" },
        { L"Window/DefaultHeight", L"integer", L"520", 320, 4320, L"", L"next_preview" },
        { L"Window/RememberSize", L"boolean", L"1", 0, 1, L"", L"next_preview" },
        { L"Window/AutoFitMedia", L"boolean", L"1", 0, 1, L"", L"next_preview" },
        { L"Window/PauseAutoFitWhenTopmost", L"boolean", L"1", 0, 1, L"", L"next_preview" },
        { L"Window/PauseAutoFitInGallery", L"boolean", L"0", 0, 1, L"", L"next_preview" },
        { L"Window/PauseAutoFitForMultipleFiles", L"boolean", L"0", 0, 1, L"", L"next_preview" },
        { L"Window/ShowAfterAutoFit", L"boolean", L"0", 0, 1, L"", L"next_preview" },
        { L"Window/DynamicAutoFit", L"boolean", L"0", 0, 1, L"", L"next_preview" },
        { L"Window/AdaptiveMinimumPercent", L"integer", L"40", 10, 100, L"", L"next_preview" },
        { L"Window/AdaptiveMaximumPercent", L"integer", L"75", 10, 100, L"", L"next_preview" },
        { L"Window/AutoFitIgnoredExtensions", L"string", L"", 0, 4096, L"", L"next_preview" },
        { L"Window/RememberPosition", L"boolean", L"0", 0, 1, L"", L"next_preview" },
        { L"Window/DoubleClickFullscreen", L"boolean", L"0", 0, 1, L"", L"immediate" },
        { L"Window/RightClickClose", L"boolean", L"0", 0, 1, L"", L"immediate" },
    };
    constexpr wchar_t registry_path[] = L"Software\\Glance\\Window";

    DWORD read_dword(const wchar_t* name, DWORD fallback) noexcept
    {
        return glance::app::read_public_dword(registry_path, name, fallback);
    }

    bool read_legacy_auto_fit() noexcept
    {
        DWORD value{};
        DWORD size = sizeof(value);
        return glance::contracts::storage::read_value(L"Software\\Glance", L"AutoFitWindowSize", REG_DWORD, &value, &size) == ERROR_SUCCESS
            ? value != 0
            : true;
    }

    void write_dword(glance::contracts::storage::Batch& key, const wchar_t* name, DWORD value) noexcept
    {
        key.set(name, REG_DWORD, reinterpret_cast<const BYTE*>(&value), sizeof(value));
    }

    std::wstring read_string(const wchar_t* name) noexcept
    {
        DWORD size{};
        if (glance::contracts::storage::read_value(registry_path, name, REG_SZ, nullptr, &size) != ERROR_SUCCESS || size < sizeof(wchar_t))
        {
            return {};
        }

        std::vector<wchar_t> buffer(size / sizeof(wchar_t));
        if (glance::contracts::storage::read_value(registry_path, name, REG_SZ, buffer.data(), &size) != ERROR_SUCCESS)
        {
            return {};
        }
        return buffer.data();
    }

    void write_string(glance::contracts::storage::Batch& key, const wchar_t* name, std::wstring_view value) noexcept
    {
        key.set(name, REG_SZ, reinterpret_cast<const BYTE*>(value.data()), static_cast<DWORD>((value.size() + 1) * sizeof(wchar_t)));
    }
}

namespace glance::app
{
    FileListPreferences load_file_list_preferences() noexcept
    {
        return { std::clamp<DWORD>(read_dword(L"FileListWidth", 220), 160, 480) };
    }

    void save_file_list_preferences(const FileListPreferences& preferences) noexcept
    {
        glance::contracts::storage::Batch key(registry_path);
        write_dword(key, L"FileListWidth", std::clamp<std::uint32_t>(preferences.width, 160, 480));
        static_cast<void>(key.commit());
    }

    WindowPreferences load_window_preferences() noexcept
    {
        WindowPreferences preferences{
            .default_width = std::clamp<DWORD>(read_dword(L"DefaultWidth", 720), 480, 7680),
            .default_height = std::clamp<DWORD>(read_dword(L"DefaultHeight", 520), 320, 4320),
            .remember_size = read_dword(L"RememberSize", 1) != 0,
            .auto_fit_media = read_dword(L"AutoFitMedia", read_legacy_auto_fit() ? 1U : 0U) != 0,
            .pause_auto_fit_when_topmost = read_dword(L"PauseAutoFitWhenTopmost", 1) != 0,
            .pause_auto_fit_in_gallery = read_dword(L"PauseAutoFitInGallery", 0) != 0,
            .pause_auto_fit_for_multiple_files = read_dword(L"PauseAutoFitForMultipleFiles", 0) != 0,
            .show_after_auto_fit = read_dword(L"ShowAfterAutoFit", 0) != 0,
            .dynamic_auto_fit = read_dword(L"DynamicAutoFit", 0) != 0,
            .adaptive_minimum_percent = std::clamp<DWORD>(
                read_dword(L"AdaptiveMinimumPercent", 40), 10, 100),
            .adaptive_maximum_percent = std::clamp<DWORD>(
                read_dword(L"AdaptiveMaximumPercent", 75), 10, 100),
            .auto_fit_ignored_extensions = read_string(L"AutoFitIgnoredExtensions"),
            .remember_position = read_dword(L"RememberPosition", 0) != 0,
            .double_click_fullscreen = read_dword(L"DoubleClickFullscreen", 0) != 0,
            .right_click_close = read_dword(L"RightClickClose", 0) != 0,
        };
        preferences.adaptive_minimum_percent = std::min(
            preferences.adaptive_minimum_percent,
            preferences.adaptive_maximum_percent);
        return preferences;
    }

    void save_window_preferences(const WindowPreferences& preferences) noexcept
    {
        glance::contracts::storage::Batch key(registry_path);

        write_dword(key, L"DefaultWidth", std::clamp<std::uint32_t>(preferences.default_width, 480, 7680));
        write_dword(key, L"DefaultHeight", std::clamp<std::uint32_t>(preferences.default_height, 320, 4320));
        write_dword(key, L"RememberSize", preferences.remember_size ? 1U : 0U);
        write_dword(key, L"AutoFitMedia", preferences.auto_fit_media ? 1U : 0U);
        write_dword(key, L"PauseAutoFitWhenTopmost", preferences.pause_auto_fit_when_topmost ? 1U : 0U);
        write_dword(key, L"PauseAutoFitInGallery", preferences.pause_auto_fit_in_gallery ? 1U : 0U);
        write_dword(key, L"PauseAutoFitForMultipleFiles", preferences.pause_auto_fit_for_multiple_files ? 1U : 0U);
        write_dword(key, L"ShowAfterAutoFit", preferences.show_after_auto_fit ? 1U : 0U);
        write_dword(key, L"DynamicAutoFit", preferences.dynamic_auto_fit ? 1U : 0U);
        write_dword(
            key,
            L"AdaptiveMinimumPercent",
            std::clamp<std::uint32_t>(preferences.adaptive_minimum_percent, 10, 100));
        write_dword(
            key,
            L"AdaptiveMaximumPercent",
            std::clamp<std::uint32_t>(preferences.adaptive_maximum_percent, 10, 100));
        write_string(key, L"AutoFitIgnoredExtensions", preferences.auto_fit_ignored_extensions);
        write_dword(key, L"RememberPosition", preferences.remember_position ? 1U : 0U);
        write_dword(
            key,
            L"DoubleClickFullscreen",
            preferences.double_click_fullscreen ? 1U : 0U);
        write_dword(key, L"RightClickClose", preferences.right_click_close ? 1U : 0U);
        static_cast<void>(key.commit());
    }

    bool auto_fit_ignores_path(
        const WindowPreferences& preferences,
        std::wstring_view path) noexcept
    {
        const auto separator = path.find_last_of(L"\\/");
        const auto dot = path.find_last_of(L'.');
        if (dot == std::wstring_view::npos ||
            (separator != std::wstring_view::npos && dot < separator) ||
            dot + 1 >= path.size())
        {
            return false;
        }

        const auto extension = path.substr(dot + 1);
        std::wstring_view remaining = preferences.auto_fit_ignored_extensions;
        while (!remaining.empty())
        {
            const auto delimiter = remaining.find(L';');
            auto token = remaining.substr(0, delimiter);
            while (!token.empty() && std::iswspace(token.front()))
            {
                token.remove_prefix(1);
            }
            while (!token.empty() && std::iswspace(token.back()))
            {
                token.remove_suffix(1);
            }
            if (!token.empty() && token.front() == L'.')
            {
                token.remove_prefix(1);
            }
            if (!token.empty() && token.size() == extension.size() &&
                _wcsnicmp(token.data(), extension.data(), extension.size()) == 0)
            {
                return true;
            }
            if (delimiter == std::wstring_view::npos)
            {
                break;
            }
            remaining.remove_prefix(delimiter + 1);
        }
        return false;
    }
}
