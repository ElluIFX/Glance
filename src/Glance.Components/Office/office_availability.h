#pragma once

#include <array>
#include <cstddef>
#include <filesystem>
#include <string_view>

namespace glance::office
{
    struct PreviewFormat
    {
        const wchar_t* extension;
        const wchar_t* missing_handler_key;
        bool supports_web_preview;
    };

    inline constexpr std::array preview_formats{
        PreviewFormat{ L".doc", L"Status.NoDocHandler", false },
        PreviewFormat{ L".docx", L"Status.NoDocxHandler", true },
        PreviewFormat{ L".xls", L"Status.NoXlsHandler", false },
        PreviewFormat{ L".xlsx", L"Status.NoXlsxHandler", true },
        PreviewFormat{ L".ppt", L"Status.NoPptHandler", false },
        PreviewFormat{ L".pptx", L"Status.NoPptxHandler", true },
    };
    inline constexpr auto all_preview_formats = (1U << preview_formats.size()) - 1U;

    struct PreviewAvailability
    {
        std::array<bool, preview_formats.size()> registered_handlers{};
        bool web_resources{};
        bool webview_runtime{};

        [[nodiscard]] bool supports(std::size_t index) const noexcept
        {
            return registered_handlers[index] ||
                (preview_formats[index].supports_web_preview && web_resources && webview_runtime);
        }
    };

    void initialize_preview_availability(const std::filesystem::path& directory) noexcept;
    [[nodiscard]] PreviewAvailability preview_availability(bool webview_available) noexcept;
    [[nodiscard]] bool preview_available(std::wstring_view path, bool webview_available) noexcept;
}
