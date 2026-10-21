#include "pch.h"
#include "MainWindow.xaml.h"
#include "dependencies/dependency_service.h"
#include "appearance_preferences.h"
#include "footer_preferences.h"
#include "fullscreen_interaction.h"
#include "generic_file_info.h"
#include "gallery_navigation.h"
#include "image_metadata_provider.h"
#include "json_preview.h"
#include "localization.h"
#include "markdown_renderer.h"
#include "media_preview_preferences.h"
#include "component_loader.h"
#include "pan_interaction.h"
#include "path_copy_preferences.h"
#include "resource.h"
#include "shell_icon_provider.h"
#include "syntax_theme.h"
#include "webview_availability.h"
#include "window_size_store.h"
#include "window_preferences.h"
#include "glance/contracts/diagnostics.h"
#include "glance/contracts/file_descriptor.h"
#include "glance/contracts/source_api.h"
#if __has_include("MainWindow.g.cpp")
#include "MainWindow.g.cpp"
#endif

#include <microsoft.ui.xaml.window.h>
#include <dwmapi.h>
#include <mfapi.h>
#include <dwrite.h>
#include <shellapi.h>
#include <shlobj_core.h>
#include <shlwapi.h>
#include <windowsx.h>
#include <winrt/Microsoft.Web.WebView2.Core.h>
#include <winrt/Windows.Data.Json.h>
#include <winrt/Microsoft.UI.Xaml.Automation.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cwctype>
#include <cmath>
#include <filesystem>
#include <iomanip>
#include <limits>
#include <optional>
#include <span>
#include <sstream>
#include <unordered_map>
#include <unordered_set>
#include <utility>

using namespace winrt;
using namespace Microsoft::UI::Xaml;
using namespace Microsoft::UI::Xaml::Controls;
using namespace Microsoft::UI::Xaml::Documents;
using namespace Microsoft::UI::Xaml::Input;

namespace
{
    bool is_editable_xaml_source(Windows::Foundation::IInspectable const& source)
    {
        auto current = source.try_as<DependencyObject>();
        while (current)
        {
            if (const auto text = current.try_as<TextBox>()) return !text.IsReadOnly();
            if (const auto text = current.try_as<RichEditBox>()) return !text.IsReadOnly();
            if (current.try_as<PasswordBox>()) return true;
            current = Media::VisualTreeHelper::GetParent(current);
        }
        return false;
    }
    glance::contracts::native_preview::PreviewVisuals native_preview_visuals(
        ElementTheme theme) noexcept
    {
        const bool dark = theme == ElementTheme::Dark;
        return {
            .background_color = dark ? RGB(32, 32, 32) : RGB(243, 243, 243),
            .text_color = dark ? RGB(255, 255, 255) : RGB(0, 0, 0),
            .color_scheme = dark ? 1U : 0U };
    }

    std::wstring_view native_preview_status_name(
        glance::contracts::native_preview::Status status) noexcept
    {
        using glance::contracts::native_preview::Status;
        switch (status)
        {
        case Status::invalid_request:
            return L"invalid request";
        case Status::open_failed:
            return L"host communication";
        case Status::handler_missing:
            return L"handler lookup";
        case Status::cancelled:
            return L"cancellation";
        case Status::handler_creation_failed:
            return L"handler creation";
        case Status::initialization_failed:
            return L"file initialization";
        case Status::window_binding_failed:
            return L"window binding";
        case Status::preview_failed:
            return L"preview rendering";
        case Status::decoder_unavailable:
            return L"media decoder";
        case Status::media_failed:
            return L"media playback";
        default:
            return L"unknown stage";
        }
    }

    winrt::hstring formatted_zoom_factor(double zoom)
    {
        std::wostringstream output;
        output << std::fixed << std::setprecision(2) << zoom << L'X';
        return winrt::hstring{ output.str() };
    }

    std::wstring format_media_duration(double seconds)
    {
        const auto total = static_cast<std::uint64_t>(std::max(0.0, seconds));
        const auto hours = total / 3600;
        const auto minutes = total / 60 % 60;
        const auto remaining = total % 60;
        std::wostringstream output;
        if (hours > 0)
        {
            output << hours << L':' << std::setfill(L'0') << std::setw(2) << minutes;
        }
        else
        {
            output << minutes;
        }
        output << L':' << std::setfill(L'0') << std::setw(2) << remaining;
        return output.str();
    }

    std::optional<std::uint64_t> parse_u64(const winrt::hstring& text)
    {
        try
        {
            std::size_t consumed{};
            const auto value = std::stoull(text.c_str(), &consumed);
            return consumed == text.size()
                ? std::optional<std::uint64_t>(value)
                : std::nullopt;
        }
        catch (...)
        {
            return std::nullopt;
        }
    }

    class AtomicCounterGuard final
    {
    public:
        explicit AtomicCounterGuard(std::atomic_uint32_t& counter) noexcept
            : counter_(counter)
        {
            counter_.fetch_add(1, std::memory_order_acq_rel);
        }

        ~AtomicCounterGuard()
        {
            counter_.fetch_sub(1, std::memory_order_acq_rel);
        }

        AtomicCounterGuard(const AtomicCounterGuard&) = delete;
        AtomicCounterGuard& operator=(const AtomicCounterGuard&) = delete;

    private:
        std::atomic_uint32_t& counter_;
    };

    struct __declspec(uuid("905a0fef-bc53-11df-8c49-001e4fc686da")) BufferByteAccess : IUnknown
    {
        virtual HRESULT STDMETHODCALLTYPE Buffer(byte** value) = 0;
    };
    constexpr std::size_t text_chunk_bytes = 256U * 1024U;
    constexpr std::uint64_t initial_markdown_preview_bytes = 8ULL * 1024ULL * 1024ULL;
    constexpr std::size_t retained_preview_buffer_limit_bytes = 8U * 1024U * 1024U;
    constexpr std::uint32_t folder_icon_pixel_size = 20;
    constexpr std::uint64_t json_sentinel_mask = 1ULL << 63U;
    constexpr std::size_t json_child_batch_size = 128;
    constexpr std::size_t json_preloaded_child_count = json_child_batch_size * 2;
    constexpr std::size_t json_depth_command_batch_size = 128;
    constexpr std::uint32_t json_all_depth = std::numeric_limits<std::uint32_t>::max();
    constexpr auto json_row_animation_duration = std::chrono::milliseconds(250);
    constexpr std::size_t maximum_json_display_characters = 512;

    bool json_preview_path(std::wstring_view path)
    {
        auto extension = std::filesystem::path(path).extension().wstring();
        std::ranges::transform(extension, extension.begin(), [](wchar_t value) {
            return static_cast<wchar_t>(std::towlower(value));
        });
        return extension == L".json" ||
            extension == L".jsonl" ||
            extension == L".ndjson";
    }

    bool json_lines_path(std::wstring_view path)
    {
        auto extension = std::filesystem::path(path).extension().wstring();
        std::ranges::transform(extension, extension.begin(), [](wchar_t value) {
            return static_cast<wchar_t>(std::towlower(value));
        });
        return extension == L".jsonl" || extension == L".ndjson";
    }

    bool json_container(glance::app::JsonNodeKind kind) noexcept
    {
        return kind == glance::app::JsonNodeKind::object ||
            kind == glance::app::JsonNodeKind::array;
    }

    Windows::UI::Color json_color(std::uint32_t value) noexcept
    {
        return {
            255,
            static_cast<std::uint8_t>((value >> 16U) & 0xFFU),
            static_cast<std::uint8_t>((value >> 8U) & 0xFFU),
            static_cast<std::uint8_t>(value & 0xFFU) };
    }

    std::wstring json_preview_text(std::wstring_view text)
    {
        if (text.size() <= maximum_json_display_characters)
        {
            return std::wstring(text);
        }

        auto length = maximum_json_display_characters;
        if (length > 0 && length < text.size() &&
            text[length - 1] >= 0xD800 && text[length - 1] <= 0xDBFF &&
            text[length] >= 0xDC00 && text[length] <= 0xDFFF)
        {
            --length;
        }
        std::wstring result(text.substr(0, length));
        result += L"...";
        return result;
    }

    void append_json_string(std::wstring& output, std::wstring_view value)
    {
        constexpr wchar_t hexadecimal[] = L"0123456789abcdef";
        output.push_back(L'\"');
        for (const auto character : value)
        {
            switch (character)
            {
            case L'\b':
                output += L"\\b";
                break;
            case L'\f':
                output += L"\\f";
                break;
            case L'\r':
                output += L"\\r";
                break;
            case L'\n':
                output += L"\\n";
                break;
            case L'\t':
                output += L"\\t";
                break;
            case L'\"':
                output += L"\\\"";
                break;
            case L'\\':
                output += L"\\\\";
                break;
            default:
                if (character < 0x20)
                {
                    output += L"\\u00";
                    output.push_back(hexadecimal[(character >> 4) & 0x0F]);
                    output.push_back(hexadecimal[character & 0x0F]);
                }
                else
                {
                    output.push_back(character);
                }
                break;
            }
        }
        output.push_back(L'\"');
    }

    std::wstring json_scalar_text(const glance::app::JsonNode& node)
    {
        const auto display_value = json_preview_text(node.value);
        if (node.kind != glance::app::JsonNodeKind::string)
        {
            return display_value;
        }
        std::wstring value;
        value.reserve(display_value.size() + 2);
        append_json_string(value, display_value);
        return value;
    }

    void append_json_indent(std::wstring& output, std::uint32_t level)
    {
        output.append(static_cast<std::size_t>(level) * 2, L' ');
    }

    bool append_serialized_json_node(
        std::wstring& output,
        const std::vector<glance::app::JsonNode>& nodes,
        const std::unordered_map<std::size_t, std::vector<std::size_t>>& children,
        std::size_t node_id,
        std::uint32_t indentation,
        bool allow_incomplete_root)
    {
        if (node_id >= nodes.size())
        {
            return false;
        }
        const auto& node = nodes[node_id];
        if (!node.complete && !(allow_incomplete_root && node.parent_id == glance::app::json_no_parent))
        {
            return false;
        }

        switch (node.kind)
        {
        case glance::app::JsonNodeKind::object:
        case glance::app::JsonNodeKind::array:
        {
            const auto iterator = children.find(node_id);
            const std::size_t child_count = iterator == children.end()
                ? 0
                : iterator->second.size();
            if (node.child_count != child_count)
            {
                return false;
            }

            const bool object = node.kind == glance::app::JsonNodeKind::object;
            output.push_back(object ? L'{' : L'[');
            if (child_count != 0)
            {
                output.push_back(L'\n');
                for (std::size_t index = 0; index < child_count; ++index)
                {
                    const auto child_id = iterator->second[index];
                    if (child_id >= nodes.size())
                    {
                        return false;
                    }
                    append_json_indent(output, indentation + 1);
                    if (object)
                    {
                        append_json_string(output, nodes[child_id].key);
                        output += L": ";
                    }
                    if (!append_serialized_json_node(
                            output,
                            nodes,
                            children,
                            child_id,
                            indentation + 1,
                            false))
                    {
                        return false;
                    }
                    if (index + 1 < child_count)
                    {
                        output.push_back(L',');
                    }
                    output.push_back(L'\n');
                }
                append_json_indent(output, indentation);
            }
            output.push_back(object ? L'}' : L']');
            return true;
        }
        case glance::app::JsonNodeKind::string:
            append_json_string(output, node.value);
            return true;
        case glance::app::JsonNodeKind::number:
        case glance::app::JsonNodeKind::boolean:
        case glance::app::JsonNodeKind::null_value:
            output += node.value;
            return true;
        default:
            return false;
        }
    }

    constexpr std::uint32_t folder_thumbnail_pixel_size = 32;
    constexpr std::size_t thumbnail_update_batch_size = 8;
    constexpr auto web_view_idle_timeout = std::chrono::minutes(1);
    constexpr auto fullscreen_chrome_interval = std::chrono::milliseconds(50);
    constexpr ULONGLONG fullscreen_chrome_hide_delay_ms = 500;
    constexpr int fullscreen_edge_reveal_dips = 4;
    constexpr int fullscreen_title_height_dips = 40;
    constexpr int fullscreen_footer_height_dips = 42;
    constexpr wchar_t web_double_click_fullscreen_enabled[] =
        L"glance:double-click-fullscreen:enabled";
    constexpr wchar_t web_double_click_fullscreen_disabled[] =
        L"glance:double-click-fullscreen:disabled";
    constexpr wchar_t web_toggle_fullscreen[] = L"glance:toggle-fullscreen";
    constexpr wchar_t web_double_click_fullscreen_script[] = LR"JS(
((doubleClickInterval) => {
  if (window.__glanceDoubleClickFullscreenInstalled) {
    return;
  }
  window.__glanceDoubleClickFullscreenInstalled = true;
  let enabled = false;
  let lastPress = -Infinity;
  let pressInterval = Infinity;
  window.addEventListener("pointerdown", (event) => {
    pressInterval = event.button === 0 ? event.timeStamp - lastPress : Infinity;
    lastPress = event.button === 0 ? event.timeStamp : -Infinity;
  }, true);
  const interactiveTags = new Set([
    "BUTTON", "INPUT", "TEXTAREA", "SELECT", "OPTION", "SUMMARY"
  ]);
  const interactiveRoles = new Set([
    "button", "checkbox", "combobox", "link", "menuitem", "radio",
    "slider", "spinbutton", "switch", "tab", "textbox"
  ]);
  window.chrome.webview.addEventListener("message", (event) => {
    if (event.data === "glance:double-click-fullscreen:enabled") {
      enabled = true;
    } else if (event.data === "glance:double-click-fullscreen:disabled") {
      enabled = false;
    }
  });
  window.addEventListener("dblclick", (event) => {
    if (!enabled || event.button !== 0 || pressInterval > doubleClickInterval) {
      return;
    }
    const interactive = event.composedPath().some((node) => {
      if (!(node instanceof Element)) {
        return false;
      }
      if (interactiveTags.has(node.tagName) || node.isContentEditable) {
        return true;
      }
      if (node.tagName === "A" && node.hasAttribute("href")) {
        return true;
      }
      return interactiveRoles.has((node.getAttribute("role") || "").toLowerCase());
    });
    if (interactive) {
      return;
    }
    event.preventDefault();
    event.stopImmediatePropagation();
    window.chrome.webview.postMessage("glance:toggle-fullscreen");
  }, true);
})
)JS";

    std::optional<std::wstring> file_url_from_path(const std::wstring& path)
    {
        const auto initial_capacity = std::max<std::size_t>(512, path.size() * 3 + 16);
        if (initial_capacity > std::numeric_limits<DWORD>::max())
        {
            return std::nullopt;
        }

        std::wstring url(initial_capacity, L'\0');
        DWORD length = static_cast<DWORD>(url.size());
        HRESULT result = UrlCreateFromPathW(path.c_str(), url.data(), &length, 0);
        if (result == E_POINTER && length > url.size())
        {
            url.resize(length);
            result = UrlCreateFromPathW(path.c_str(), url.data(), &length, 0);
        }
        if (FAILED(result))
        {
            return std::nullopt;
        }

        url.resize(length);
        while (!url.empty() && url.back() == L'\0')
        {
            url.pop_back();
        }
        return url;
    }

    POINT window_position_for_center_offset(
        const RECT& monitor_area,
        const RECT& work_area,
        int width,
        int height,
        POINT center_offset) noexcept
    {
        const int centered_x = monitor_area.left + (monitor_area.right - monitor_area.left - width) / 2;
        const int centered_y = monitor_area.top + (monitor_area.bottom - monitor_area.top - height) / 2;
        return {
            std::clamp(
                centered_x + center_offset.x,
                work_area.left,
                std::max(work_area.left, work_area.right - width)),
            std::clamp(
                centered_y + center_offset.y,
                work_area.top,
                std::max(work_area.top, work_area.bottom - height)) };
    }

    enum class ArchiveColumnKind
    {
        name,
        type,
        modified_time,
        compressed_size,
        original_size,
    };

    struct ArchiveColumnSpec
    {
        ArchiveColumnKind kind;
        double width;
    };

    constexpr std::array folder_columns{
        ArchiveColumnSpec{ ArchiveColumnKind::name, 0.0 },
        ArchiveColumnSpec{ ArchiveColumnKind::type, 110.0 },
        ArchiveColumnSpec{ ArchiveColumnKind::modified_time, 150.0 },
        ArchiveColumnSpec{ ArchiveColumnKind::original_size, 90.0 },
    };
    constexpr std::array archive_columns_with_compressed_size{
        ArchiveColumnSpec{ ArchiveColumnKind::name, 0.0 },
        ArchiveColumnSpec{ ArchiveColumnKind::type, 90.0 },
        ArchiveColumnSpec{ ArchiveColumnKind::compressed_size, 110.0 },
        ArchiveColumnSpec{ ArchiveColumnKind::original_size, 110.0 },
    };
    constexpr std::array archive_columns_without_compressed_size{
        ArchiveColumnSpec{ ArchiveColumnKind::name, 0.0 },
        ArchiveColumnSpec{ ArchiveColumnKind::type, 100.0 },
        ArchiveColumnSpec{ ArchiveColumnKind::original_size, 110.0 },
    };

    std::span<const ArchiveColumnSpec> archive_columns(
        bool is_directory,
        bool compressed_size_available) noexcept
    {
        if (is_directory)
        {
            return folder_columns;
        }
        return compressed_size_available
            ? std::span<const ArchiveColumnSpec>(archive_columns_with_compressed_size)
            : std::span<const ArchiveColumnSpec>(archive_columns_without_compressed_size);
    }

    void configure_archive_columns(
        const Grid& grid,
        std::span<const ArchiveColumnSpec> columns_to_add)
    {
        auto columns = grid.ColumnDefinitions();
        columns.Clear();
        for (const auto& spec : columns_to_add)
        {
            ColumnDefinition column;
            column.Width(spec.width == 0.0
                ? GridLength{ 1, GridUnitType::Star }
                : GridLength{ spec.width, GridUnitType::Pixel });
            columns.Append(column);
        }
    }

    int compare_case_insensitive(const std::wstring& left, const std::wstring& right) noexcept
    {
        return _wcsicmp(left.c_str(), right.c_str());
    }

    int compare_unsigned(std::uint64_t left, std::uint64_t right) noexcept
    {
        return left < right ? -1 : left > right ? 1 : 0;
    }

    void sort_folder_entries(
        std::vector<glance::app::ArchiveEntry>& entries,
        const glance::app::FolderPreviewPreferences& preferences)
    {
        std::ranges::sort(entries, [&preferences](const auto& left, const auto& right) {
            if (left.is_folder != right.is_folder)
            {
                return left.is_folder > right.is_folder;
            }

            int comparison{};
            switch (preferences.sort_field)
            {
            case glance::app::FolderSortField::type:
                comparison = compare_case_insensitive(left.type_name, right.type_name);
                break;
            case glance::app::FolderSortField::modified_time:
                comparison = compare_unsigned(left.modified_time, right.modified_time);
                break;
            case glance::app::FolderSortField::size:
                comparison = compare_unsigned(left.original_size, right.original_size);
                break;
            case glance::app::FolderSortField::name:
            default:
                comparison = compare_case_insensitive(left.name, right.name);
                break;
            }
            if (comparison == 0)
            {
                comparison = compare_case_insensitive(left.name, right.name);
            }
            return preferences.ascending ? comparison < 0 : comparison > 0;
        });
    }

    void copy_component_directory_value(
        const glance::app::FileDirectoryColumn& column,
        const glance::app::FileDirectoryValue& value,
        glance::app::ArchiveEntry& entry)
    {
        entry.values.push_back(glance::app::ArchiveEntryValue{
            .kind = static_cast<std::uint32_t>(value.kind),
            .unsigned_value = value.unsigned_value,
            .ratio_value = value.ratio_value,
            .text = value.text });
        if (column.id == L"type")
        {
            entry.type_name = value.text;
        }
        else if (column.id == L"modified")
        {
            entry.modified_time = value.unsigned_value;
        }
        else if (column.id == L"packed-size")
        {
            entry.compressed_size = value.unsigned_value;
            entry.compressed_size_known =
                value.kind != glance::contracts::components::FileDirectoryValueKind::none;
        }
        else if (column.id == L"size")
        {
            entry.original_size = value.unsigned_value;
            entry.original_size_known =
                value.kind != glance::contracts::components::FileDirectoryValueKind::none;
        }
    }

    bool append_component_directory_tree(
        const std::shared_ptr<void>& session,
        const glance::app::FileDirectoryDescriptor& descriptor,
        std::uint64_t parent_node_id,
        std::size_t depth,
        std::vector<glance::app::ArchiveEntry>& destination,
        glance::app::ArchivePreview& preview,
        std::unordered_set<std::uint64_t>& visited)
    {
        constexpr std::size_t maximum_depth = 6;
        std::uint32_t offset{};
        while (preview.entry_count < glance::app::maximum_preview_entries)
        {
            auto page = glance::app::enumerate_component_file_directory(
                session,
                parent_node_id,
                offset,
                128);
            if (page.failed)
            {
                return false;
            }
            for (auto& source : page.entries)
            {
                if (preview.entry_count >= glance::app::maximum_preview_entries)
                {
                    preview.truncated = true;
                    preview.entry_limit_reached = true;
                    return true;
                }
                if (source.node_id == 0 || !visited.insert(source.node_id).second)
                {
                    return false;
                }
                glance::app::ArchiveEntry entry;
                entry.name = std::move(source.name);
                entry.path = source.icon_key;
                entry.is_folder = source.is_folder;
                const auto value_count = std::min(
                    source.values.size(),
                    descriptor.columns.size());
                entry.values.reserve(value_count);
                for (std::size_t index = 0; index < value_count; ++index)
                {
                    copy_component_directory_value(
                        descriptor.columns[index],
                        source.values[index],
                        entry);
                }
                ++preview.entry_count;
                if (!entry.is_folder)
                {
                    ++preview.file_count;
                }
                if (entry.is_folder && source.has_children)
                {
                    if (depth < maximum_depth)
                    {
                        if (!append_component_directory_tree(
                                session,
                                descriptor,
                                source.node_id,
                                depth + 1,
                                entry.children,
                                preview,
                                visited))
                        {
                            return false;
                        }
                    }
                    else
                    {
                        preview.truncated = true;
                        preview.depth_limited = true;
                    }
                }
                destination.push_back(std::move(entry));
            }
            offset += static_cast<std::uint32_t>(page.entries.size());
            if (offset >= page.total)
            {
                return true;
            }
            if (page.entries.empty())
            {
                return false;
            }
        }
        preview.truncated = true;
        preview.entry_limit_reached = true;
        return true;
    }

    void apply_component_directory_summary(
        const glance::app::FileDirectoryDescriptor& descriptor,
        glance::app::ArchivePreview& preview)
    {
        preview.truncated = preview.truncated || descriptor.truncated;
        preview.depth_limited = preview.depth_limited || descriptor.depth_limited;
        for (const auto& field : descriptor.info_fields)
        {
            if (field.id == L"file-count")
            {
                preview.file_count = static_cast<std::size_t>(field.value.unsigned_value);
            }
            else if (field.id == L"packed-size")
            {
                preview.compressed_size = field.value.unsigned_value;
                preview.compressed_size_known = true;
            }
            else if (field.id == L"original-size")
            {
                preview.original_size = field.value.unsigned_value;
                preview.original_size_known = true;
            }
            else if (field.id == L"encrypted")
            {
                preview.encrypted = field.value.unsigned_value != 0;
            }
        }
        preview.entry_compressed_size_available = std::ranges::any_of(
            descriptor.columns,
            [](const auto& column) { return column.id == L"packed-size"; });
    }

    ScrollViewer find_scroll_viewer(const DependencyObject& root)
    {
        if (root == nullptr)
        {
            return nullptr;
        }
        if (const auto viewer = root.try_as<ScrollViewer>())
        {
            return viewer;
        }
        const int child_count =
            Microsoft::UI::Xaml::Media::VisualTreeHelper::GetChildrenCount(root);
        for (int index = 0; index < child_count; ++index)
        {
            if (const auto viewer = find_scroll_viewer(
                    Microsoft::UI::Xaml::Media::VisualTreeHelper::GetChild(root, index)))
            {
                return viewer;
            }
        }
        return nullptr;
    }

    Microsoft::UI::Xaml::Media::Imaging::WriteableBitmap create_pdf_bitmap(
        const glance::app::PagedDocumentRenderResult& rendered)
    {
        Microsoft::UI::Xaml::Media::Imaging::WriteableBitmap bitmap(
            static_cast<std::int32_t>(rendered.pixel_width),
            static_cast<std::int32_t>(rendered.pixel_height));
        auto access = bitmap.PixelBuffer().as<BufferByteAccess>();
        byte* destination{};
        winrt::check_hresult(access->Buffer(&destination));
        const std::size_t destination_stride =
            static_cast<std::size_t>(rendered.pixel_width) * 4U;
        for (std::uint32_t row = 0; row < rendered.pixel_height; ++row)
        {
            std::memcpy(
                destination + static_cast<std::size_t>(row) * destination_stride,
                rendered.pixels.data() + static_cast<std::size_t>(row) * rendered.stride,
                destination_stride);
        }
        bitmap.Invalidate();
        return bitmap;
    }

    std::wstring format_media_bitrate(std::uint32_t bitrate)
    {
        if (bitrate == 0)
        {
            return {};
        }
        std::wostringstream output;
        if (bitrate >= 1000000)
        {
            output << std::fixed << std::setprecision(1) << bitrate / 1000000.0 << L"Mbps";
        }
        else
        {
            output << (bitrate + 500) / 1000 << L"kbps";
        }
        return output.str();
    }

    std::wstring format_media_subtype(winrt::hstring const& subtype)
    {
        std::wstring result(subtype);
        if (result.size() <= 16)
        {
            std::ranges::transform(result, result.begin(), [](wchar_t value) {
                return static_cast<wchar_t>(std::towupper(value));
            });
        }
        return result;
    }

    std::wstring format_media_frame_rate(
        const Windows::Media::MediaProperties::MediaRatio& ratio)
    {
        if (ratio == nullptr || ratio.Denominator() == 0 || ratio.Numerator() == 0)
        {
            return {};
        }
        const double frame_rate =
            static_cast<double>(ratio.Numerator()) / ratio.Denominator();
        std::wostringstream output;
        output << std::fixed << std::setprecision(
            std::abs(frame_rate - std::round(frame_rate)) < 0.01 ? 0 : 2)
               << frame_rate << L"fps";
        return output.str();
    }

    std::wstring format_image_metadata(const glance::app::ImageMetadata& metadata)
    {
        using glance::app::ImageMetadataSection;
        constexpr std::array sections{
            std::pair{ ImageMetadataSection::capture, std::wstring_view{ L"ImageMetadataCaptureSection" } },
            std::pair{ ImageMetadataSection::camera, std::wstring_view{ L"ImageMetadataCameraSection" } },
            std::pair{ ImageMetadataSection::image, std::wstring_view{ L"ImageMetadataImageSection" } },
            std::pair{ ImageMetadataSection::location, std::wstring_view{ L"ImageMetadataLocationSection" } },
            std::pair{ ImageMetadataSection::details, std::wstring_view{ L"ImageMetadataDetailsSection" } },
        };

        std::wstring result;
        for (const auto& [section, resource_key] : sections)
        {
            bool section_started{};
            for (const auto& entry : metadata.entries)
            {
                if (entry.section != section)
                {
                    continue;
                }
                if (!section_started)
                {
                    if (!result.empty())
                    {
                        result.append(L"\n\n");
                    }
                    result.append(glance::app::localize(resource_key));
                    section_started = true;
                }
                result.append(L"\n").append(entry.name).append(L": ").append(entry.value);
            }
        }
        return result;
    }

    std::wstring sanitize_metadata_json_value(std::wstring_view value)
    {
        std::wstring result;
        result.reserve(value.size());
        for (const auto character : value)
        {
            const bool directional_control =
                character == L'\u061c' ||
                character == L'\u200e' ||
                character == L'\u200f' ||
                (character >= L'\u202a' && character <= L'\u202e') ||
                (character >= L'\u2066' && character <= L'\u2069') ||
                character == L'\ufeff';
            if (!directional_control)
            {
                result.push_back(character);
            }
        }
        return result;
    }

    std::wstring pretty_print_json(std::wstring_view json)
    {
        std::wstring result;
        result.reserve(json.size() + json.size() / 4);
        std::size_t indentation{};
        bool in_string{};
        bool escaped{};
        const auto append_new_line = [&] {
            result.push_back(L'\n');
            result.append(indentation * 4, L' ');
        };

        for (std::size_t index = 0; index < json.size(); ++index)
        {
            const auto character = json[index];
            if (in_string)
            {
                result.push_back(character);
                if (escaped)
                {
                    escaped = false;
                }
                else if (character == L'\\')
                {
                    escaped = true;
                }
                else if (character == L'"')
                {
                    in_string = false;
                }
                continue;
            }
            if (character == L'"')
            {
                in_string = true;
                result.push_back(character);
                continue;
            }
            if (std::iswspace(character))
            {
                continue;
            }
            if (character == L'{' || character == L'[')
            {
                result.push_back(character);
                const wchar_t closing = character == L'{' ? L'}' : L']';
                if (index + 1 < json.size() && json[index + 1] != closing)
                {
                    ++indentation;
                    append_new_line();
                }
                continue;
            }
            if (character == L'}' || character == L']')
            {
                const wchar_t opening = character == L'}' ? L'{' : L'[';
                if (index != 0 && json[index - 1] != opening)
                {
                    --indentation;
                    append_new_line();
                }
                result.push_back(character);
                continue;
            }
            if (character == L',')
            {
                result.push_back(character);
                append_new_line();
                continue;
            }
            if (character == L':')
            {
                result.append(L": ");
                continue;
            }
            result.push_back(character);
        }
        return result;
    }

    std::wstring format_image_metadata_json(const glance::app::ImageMetadata& metadata)
    {
        using namespace winrt::Windows::Data::Json;
        JsonObject root;
        for (const auto& entry : metadata.entries)
        {
            if (!entry.canonical_name.empty() && !entry.raw_value.empty())
            {
                const auto raw_value = sanitize_metadata_json_value(entry.raw_value);
                IJsonValue json_value = JsonValue::CreateStringValue(raw_value);
                const auto first = std::ranges::find_if_not(raw_value, [](wchar_t character) {
                    return std::iswspace(character) != 0;
                });
                if (first != raw_value.end() && (*first == L'{' || *first == L'['))
                {
                    try
                    {
                        json_value = JsonValue::Parse(hstring(raw_value));
                    }
                    catch (const hresult_error&)
                    {
                    }
                }
                root.SetNamedValue(
                    entry.canonical_name,
                    json_value);
            }
        }
        return root.Size() == 0
            ? std::wstring{}
            : pretty_print_json(std::wstring(root.Stringify()));
    }

    void set_information_panel_text(
        const RichTextBlock& control,
        std::wstring_view text,
        bool sectioned)
    {
        control.Blocks().Clear();
        if (text.empty())
        {
            return;
        }

        Paragraph paragraph;
        bool section_start = true;
        std::size_t cursor{};
        while (cursor < text.size())
        {
            const auto line_end = text.find(L'\n', cursor);
            auto line = text.substr(
                cursor,
                line_end == std::wstring_view::npos
                    ? text.size() - cursor
                    : line_end - cursor);
            if (line.ends_with(L'\r'))
            {
                line.remove_suffix(1);
            }
            if (!line.empty())
            {
                Run run;
                run.Text(hstring(line));
                if (sectioned && section_start)
                {
                    run.FontWeight(Windows::UI::Text::FontWeights::SemiBold());
                }
                paragraph.Inlines().Append(run);
                section_start = false;
            }
            else
            {
                section_start = true;
            }
            if (line_end == std::wstring_view::npos)
            {
                break;
            }
            paragraph.Inlines().Append(LineBreak{});
            cursor = line_end + 1;
        }
        control.Blocks().Append(paragraph);
    }

}

namespace winrt::Glance::App::implementation
{
    HHOOK MainWindow::preview_navigation_hook_{};
    std::vector<MainWindow*> MainWindow::preview_navigation_windows_;

    MainWindow::MainWindow()
    {
        GUID cli_id{};
        check_hresult(CoCreateGuid(&cli_id));
        wchar_t cli_id_text[39]{};
        StringFromGUID2(cli_id, cli_id_text, 39);
        cli_id_.assign(cli_id_text + 1, 36);
        std::transform(cli_id_.begin(), cli_id_.end(), cli_id_.begin(), [](wchar_t value) {
            return value >= L'A' && value <= L'F' ? static_cast<wchar_t>(value + (L'a' - L'A')) : value;
        });
        glance::contracts::log_event(L"MainWindow InitializeComponent begin.");
        InitializeComponent();
        glance::contracts::log_event(L"MainWindow InitializeComponent complete.");
        folder_preview_preferences_ = glance::app::load_folder_preview_preferences();
        file_list_preferences_ = glance::app::load_file_list_preferences();
        ApplyLocalizedResources();
        ApplyAppearancePreferences();
        text_preferences_ = glance::app::load_text_preferences();
        footer_preferences_ = glance::app::load_footer_preferences();
        ApplyWindowPreferences();
        PreviewContentHost().AddHandler(
            UIElement::PointerPressedEvent(),
            box_value<PointerEventHandler>([this](IInspectable const&, PointerRoutedEventArgs const& args) {
                const auto now = GetTickCount64();
                const bool primary = args.GetCurrentPoint(PreviewContentHost()).Properties().IsLeftButtonPressed();
                fullscreen_fast_double_tap_ = primary && fullscreen_last_press_tick_ != 0 &&
                    now - fullscreen_last_press_tick_ <= glance::app::fullscreen_double_click_interval(GetDoubleClickTime());
                fullscreen_last_press_tick_ = primary ? now : 0;
            }), true);
        PreviewContentHost().AddHandler(
            UIElement::DoubleTappedEvent(),
            box_value<Input::DoubleTappedEventHandler>(
                { this, &MainWindow::PreviewContentHost_DoubleTapped }),
            true);
        configure_window();
        glance::contracts::log_event(L"MainWindow native configuration complete.");
        fullscreen_chrome_timer_ = DispatcherTimer();
        fullscreen_chrome_timer_.Interval(fullscreen_chrome_interval);
        media_timer_ = DispatcherTimer();
        media_timer_.Interval(std::chrono::milliseconds(250));
        const auto weak = get_weak();
        PreviewContentHost().SizeChanged([weak](IInspectable const&, SizeChangedEventArgs const&) {
            if (const auto self = weak.get())
            {
                self->update_preview_navigation_ui();
            }
        });
        FileListToggleButton().Click([weak](IInspectable const&, RoutedEventArgs const&) {
            if (const auto self = weak.get())
            {
                self->file_list_collapsed_ = !self->file_list_collapsed_;
                self->update_preview_navigation_ui();
            }
        });
        FileListResizeHandle().PointerPressed([weak](IInspectable const&, PointerRoutedEventArgs const& args) {
            if (const auto self = weak.get(); self &&
                args.GetCurrentPoint(self->FileListResizeHandle()).Properties().IsLeftButtonPressed())
            {
                self->file_list_resizing_ = self->FileListResizeHandle().CapturePointer(args.Pointer());
                self->file_list_resize_offset_ = self->FileListColumn().ActualWidth() -
                    args.GetCurrentPoint(self->PreviewContentHost()).Position().X;
                args.Handled(true);
            }
        });
        FileListResizeHandle().PointerMoved([weak](IInspectable const&, PointerRoutedEventArgs const& args) {
            if (const auto self = weak.get(); self && self->file_list_resizing_)
            {
                const auto maximum = std::clamp(self->PreviewContentHost().ActualWidth() - 280.0, 160.0, 480.0);
                self->file_list_preferences_.width = static_cast<std::uint32_t>(std::clamp(
                    args.GetCurrentPoint(self->PreviewContentHost()).Position().X + self->file_list_resize_offset_, 160.0, maximum));
                self->update_preview_navigation_ui();
                args.Handled(true);
            }
        });
        FileListResizeHandle().PointerReleased([weak](IInspectable const&, PointerRoutedEventArgs const& args) {
            if (const auto self = weak.get(); self && self->file_list_resizing_)
            {
                self->FileListResizeHandle().ReleasePointerCaptures();
                args.Handled(true);
            }
        });
        FileListResizeHandle().PointerCaptureLost([weak](IInspectable const&, PointerRoutedEventArgs const&) {
            if (const auto self = weak.get(); self && self->file_list_resizing_)
            {
                self->file_list_resizing_ = false;
                glance::app::save_file_list_preferences(self->file_list_preferences_);
            }
        });
        FileListResizeHandle().as<IUIElementProtected>().ProtectedCursor(
            Microsoft::UI::Input::InputSystemCursor::Create(Microsoft::UI::Input::InputSystemCursorShape::SizeWestEast));
        PreviewContentHost().LayoutUpdated([weak](IInspectable const&, IInspectable const&) {
            if (const auto self = weak.get()) self->update_preview_mouse_bounds();
        });
        RootGrid().AddHandler(UIElement::PointerPressedEvent(), box_value<PointerEventHandler>([weak](IInspectable const&, PointerRoutedEventArgs const& args) {
            if (const auto self = weak.get(); self && self->active_component_view_)
            {
                self->component_input_active_ = is_editable_xaml_source(args.OriginalSource());
                self->update_input_activation();
                if (self->component_input_active_) SetForegroundWindow(self->window_);
                self->update_state();
            }
        }), true);
        TextSelectionCopyButton().SizeChanged([weak](IInspectable const&, SizeChangedEventArgs const&) {
            if (const auto self = weak.get()) self->update_text_editor_occlusions();
        });
        RootGrid().PreviewKeyDown([weak](IInspectable const&, KeyRoutedEventArgs const& args) {
            if (const auto self = weak.get(); self && self->visible_ &&
                self->handle_text_search_key(static_cast<WPARAM>(args.Key())))
            {
                args.Handled(true);
                return;
            }
            if (const auto self = weak.get(); self && self->visible_ && !self->detached_ &&
                !self->component_input_active_ && self->password_prompt_target_ == PasswordPromptTarget::none &&
                !self->xaml_modal_overlay_active_ && args.Key() == Windows::System::VirtualKey::Space &&
                !(GetKeyState(VK_CONTROL) & 0x8000) && !(GetKeyState(VK_MENU) & 0x8000) &&
                !(GetKeyState(VK_SHIFT) & 0x8000) && !(GetKeyState(VK_LWIN) & 0x8000) && !(GetKeyState(VK_RWIN) & 0x8000))
            {
                args.Handled(true);
                self->HidePreview();
            }
        });
        RootGrid().GotFocus([weak](IInspectable const&, RoutedEventArgs const&) {
            if (const auto self = weak.get(); self && self->active_component_view_ && self->RootGrid().XamlRoot())
            {
                self->component_input_active_ = is_editable_xaml_source(
                    Input::FocusManager::GetFocusedElement(self->RootGrid().XamlRoot()));
                self->update_input_activation();
                if (self->component_input_active_) SetForegroundWindow(self->window_);
                self->update_state();
            }
        });
        Closed([weak](IInspectable const&, WindowEventArgs const&) {
            if (const auto self = weak.get())
            {
                if (self->fullscreen_chrome_timer_ != nullptr)
                {
                    self->fullscreen_chrome_timer_.Stop();
                }
                if (self->preview_notice_timer_) self->preview_notice_timer_.Stop();
                self->acrylic_backdrop_.reset();
            }
        });
        fullscreen_chrome_timer_.Tick([weak](IInspectable const&, IInspectable const&) {
            if (const auto self = weak.get())
            {
                self->update_fullscreen_chrome();
            }
        });
        media_timer_.Tick([weak](IInspectable const&, IInspectable const&) {
            if (const auto self = weak.get())
            {
                self->update_media_controls();
            }
        });
        initialize_media_player();
        initialize_text_search();
        initialize_gallery_controls();
        web_view_idle_timer_ = DispatcherTimer();
        web_view_idle_timer_.Interval(web_view_idle_timeout);
        web_view_idle_timer_.Tick([weak](IInspectable const&, IInspectable const&) {
            if (const auto self = weak.get())
            {
                self->web_view_idle_timer_.Stop();
                const bool active = self->visible_ && !self->basic_info_mode_ &&
                    self->markdown_preview_ &&
                    (self->current_kind_ == glance::app::PreviewKind::markdown ||
                     self->current_kind_ == glance::app::PreviewKind::web) &&
                    self->WebPreviewHost().Visibility() == Visibility::Visible;
                if (active)
                {
                    return;
                }
                self->release_web_view_control();
            }
        });
    }

    void MainWindow::InitializeSession(
        std::uint64_t instance_id,
        StateCallback callback,
        GalleryRequestCallback gallery_request_callback)
    {
        instance_id_ = instance_id;
        state_callback_ = std::move(callback);
        gallery_request_callback_ = std::move(gallery_request_callback);
    }

    bool MainWindow::send_gallery_request(
        std::wstring_view operation,
        std::uint64_t request_id,
        std::uint32_t page_start,
        std::uint32_t target_index,
        int navigation_steps)
    {
        if (!gallery_request_callback_)
        {
            return false;
        }
        using namespace winrt::Windows::Data::Json;
        JsonObject root;
        root.SetNamedValue(L"operation", JsonValue::CreateStringValue(operation));
        root.SetNamedValue(L"windowId", JsonValue::CreateStringValue(std::to_wstring(instance_id_)));
        root.SetNamedValue(L"requestId", JsonValue::CreateStringValue(std::to_wstring(request_id)));
        root.SetNamedValue(L"sessionId", JsonValue::CreateStringValue(std::to_wstring(gallery_session_id_)));
        const bool folder_source = gallery_uses_folder_source();
        root.SetNamedValue(
            L"sourceWindow",
            JsonValue::CreateStringValue(std::to_wstring(
                folder_source ? 0 : reinterpret_cast<std::uintptr_t>(source_window_))));
        root.SetNamedValue(L"sourceId", JsonValue::CreateStringValue(folder_source ? L"" : source_id_));
        root.SetNamedValue(L"pageStart", JsonValue::CreateNumberValue(page_start));
        root.SetNamedValue(L"pageCount", JsonValue::CreateNumberValue(64));
        root.SetNamedValue(L"targetIndex", JsonValue::CreateNumberValue(target_index));
        root.SetNamedValue(L"navigationSteps", JsonValue::CreateNumberValue(navigation_steps));
        root.SetNamedValue(L"loop", JsonValue::CreateBooleanValue(loop_gallery_enabled_));
        if (operation == L"open" && current_index_ < files_.size())
        {
            root.SetNamedValue(L"currentPath", JsonValue::CreateStringValue(files_[current_index_].path));
            JsonArray extensions;
            if (gallery_same_extension_only_ || gallery_same_extension_override_)
            {
                const auto extension = glance::app::normalize_gallery_extension(
                    std::filesystem::path(files_[current_index_].path).extension().wstring());
                if (!extension.empty())
                {
                    extensions.Append(JsonValue::CreateStringValue(extension));
                }
            }
            else
            {
                for (const auto& extension : glance::app::gallery_extensions(gallery_media_kind_))
                {
                    extensions.Append(JsonValue::CreateStringValue(extension));
                }
            }
            root.SetNamedValue(L"extensions", extensions);
        }
        return gallery_request_callback_(winrt::to_string(root.Stringify()));
    }

    void MainWindow::open_gallery(bool preserve_navigation)
    {
        if (!gallery_source_available() || (!gallery_uses_folder_source() && source_window_ == nullptr) ||
            current_index_ >= files_.size() ||
            gallery_media_kind_ ==
                glance::contracts::components::GalleryMediaKind::none)
        {
            glance::contracts::log_event(
                L"Gallery request rejected before dispatch: source kind " +
                std::to_wstring(source_kind_) + L", source window " +
                std::to_wstring(reinterpret_cast<std::uintptr_t>(source_window_)) + L".");
            leave_gallery(false, false);
            show_preview_notice(L"GalleryUnavailableNotice");
            return;
        }
        if (!preserve_navigation)
        {
            gallery_pending_navigation_steps_ = 0;
        }
        gallery_session_id_ = 0;
        gallery_page_request_id_ = 0;
        gallery_select_request_id_ = 0;
        gallery_total_count_ = 0;
        gallery_total_known_ = true;
        gallery_current_index_ = 0;
        gallery_desired_index_ = 0;
        gallery_pending_target_.reset();
        gallery_page_select_after_load_ = false;
        gallery_items_.clear();
        cancel_gallery_preloads();
        gallery_image_cache_.clear();
        pending_gallery_image_.reset();
        gallery_wheel_delta_ = 0;
        gallery_mode_ = GalleryMode::opening;
        GalleryModeButton().IsChecked(true);
        gallery_open_request_id_ = ++gallery_request_sequence_;
        if (!send_gallery_request(L"open", gallery_open_request_id_))
        {
            leave_gallery(false, false);
            show_preview_notice(L"GalleryUnavailableNotice");
            return;
        }
        if (!preserve_navigation)
        {
            show_preview_notice(L"GalleryScrollModeNotice");
            const auto preferences = glance::app::load_window_preferences();
            if (preferences.auto_fit_media && preferences.pause_auto_fit_in_gallery)
            {
                show_preview_notice(L"AutoFitPausedNotice");
            }
        }
    }

    bool MainWindow::gallery_uses_folder_source() const noexcept
    {
        return !preview_navigation_.empty() && current_index_ < files_.size() &&
            files_[current_index_].is_filesystem;
    }

    bool MainWindow::gallery_source_available() const noexcept
    {
        if (gallery_uses_folder_source() || source_kind_ == 1)
        {
            return true;
        }
        const auto required =
            static_cast<std::uint64_t>(glance::contracts::sources::Capability::item_list) |
            static_cast<std::uint64_t>(glance::contracts::sources::Capability::focus_change);
        return source_kind_ == 3 && !source_id_.empty() &&
            (source_capabilities_ & required) == required;
    }

    void MainWindow::leave_gallery(bool show_notice, bool notify_core)
    {
        const bool was_gallery = gallery_mode_ != GalleryMode::inactive;
        gallery_slider_dragging_ = false;
        gallery_slider_target_.reset();
        if (was_gallery && notify_core && gallery_request_callback_)
        {
            const auto request_id = ++gallery_request_sequence_;
            static_cast<void>(send_gallery_request(L"close", request_id));
        }
        gallery_mode_ = GalleryMode::inactive;
        gallery_same_extension_override_ = false;
        GalleryModeButton().IsChecked(false);
        gallery_session_id_ = 0;
        gallery_open_request_id_ = 0;
        gallery_page_request_id_ = 0;
        gallery_select_request_id_ = 0;
        gallery_total_count_ = 0;
        gallery_total_known_ = true;
        gallery_current_index_ = 0;
        gallery_desired_index_ = 0;
        gallery_pending_target_.reset();
        gallery_page_select_after_load_ = false;
        gallery_pending_navigation_steps_ = 0;
        gallery_wheel_delta_ = 0;
        gallery_items_.clear();
        cancel_gallery_preloads();
        gallery_image_cache_.clear();
        pending_gallery_image_.reset();
        update_title_text();
        if (was_gallery && show_notice)
        {
            show_preview_notice(
                gallery_media_kind_ ==
                        glance::contracts::components::GalleryMediaKind::image
                    ? L"ImageWheelZoomModeNotice"
                    : L"MediaWheelControlModeNotice");
        }
    }

    void MainWindow::toggle_gallery_mode()
    {
        if (gallery_mode_ == GalleryMode::inactive)
        {
            gallery_same_extension_override_ = false;
            open_gallery();
            return;
        }
        leave_gallery(true);
    }

    void MainWindow::request_gallery_page(std::uint32_t target_index, bool select_after_load)
    {
        if (gallery_mode_ != GalleryMode::active || gallery_total_count_ == 0)
        {
            return;
        }
        gallery_page_select_after_load_ = select_after_load;
        if (select_after_load)
        {
            gallery_pending_target_ = target_index;
        }
        std::uint32_t page_start = target_index > 32 ? target_index - 32 : 0;
        if (gallery_total_count_ > 64)
        {
            page_start = std::min(page_start, gallery_total_count_ - 64);
        }
        gallery_page_request_id_ = ++gallery_request_sequence_;
        if (!send_gallery_request(L"page", gallery_page_request_id_, page_start))
        {
            leave_gallery(false, false);
            show_preview_notice(L"GalleryUnavailableNotice");
        }
    }

    void MainWindow::request_gallery_selection(std::uint32_t target_index)
    {
        if (gallery_mode_ != GalleryMode::active)
        {
            return;
        }
        if (!gallery_items_.contains(target_index))
        {
            gallery_select_request_id_ = 0;
            request_gallery_page(target_index);
            return;
        }
        gallery_page_select_after_load_ = false;
        gallery_pending_target_ = target_index;
        gallery_select_request_id_ = ++gallery_request_sequence_;
        if (!send_gallery_request(L"select", gallery_select_request_id_, 0, target_index))
        {
            leave_gallery(false, false);
            show_preview_notice(L"GalleryUnavailableNotice");
        }
    }

    void MainWindow::navigate_gallery(int steps)
    {
        if (gallery_mode_ != GalleryMode::active ||
            (gallery_total_known_ && gallery_total_count_ <= 1) || steps == 0)
        {
            return;
        }
        if (!gallery_total_known_)
        {
            gallery_pending_navigation_steps_ += steps;
            gallery_select_request_id_ = ++gallery_request_sequence_;
            if (!send_gallery_request(
                    L"navigate",
                    gallery_select_request_id_,
                    0,
                    0,
                    gallery_pending_navigation_steps_))
            {
                leave_gallery(false, false);
                show_preview_notice(L"GalleryUnavailableNotice");
            }
            return;
        }
        const auto target = glance::app::gallery_target_index(
            gallery_desired_index_,
            steps,
            gallery_total_count_,
            loop_gallery_enabled_);
        if (target == gallery_desired_index_)
        {
            return;
        }
        gallery_desired_index_ = target;
        gallery_pending_navigation_steps_ += steps;
        request_gallery_selection(gallery_desired_index_);
        update_gallery_controls();
    }

    bool MainWindow::handle_gallery_wheel(int delta)
    {
        if (gallery_mode_ == GalleryMode::inactive)
        {
            return false;
        }
        gallery_wheel_delta_ += delta;
        const int notches = gallery_wheel_delta_ / WHEEL_DELTA;
        if (notches != 0)
        {
            gallery_wheel_delta_ -= notches * WHEEL_DELTA;
            const int steps = -notches;
            if (gallery_mode_ == GalleryMode::opening)
            {
                gallery_pending_navigation_steps_ += steps;
            }
            else
            {
                navigate_gallery(steps);
            }
        }
        return true;
    }

    void MainWindow::apply_gallery_file(std::uint32_t index, glance::app::PreviewFile file)
    {
        if (gallery_mode_ != GalleryMode::active || index != gallery_desired_index_)
        {
            return;
        }
        const auto kind = glance::app::resolve_preview_kind(file.path);
        if (kind == glance::app::PreviewKind::image)
        {
            const auto cached = gallery_image_cache_.find(gallery_image_cache_key(file));
            pending_gallery_image_ = cached != gallery_image_cache_.end()
                ? std::optional<GalleryImageCacheEntry>(cached->second)
                : std::nullopt;
        }
        else
        {
            pending_gallery_image_.reset();
        }
        files_.assign(1, std::move(file));
        current_index_ = 0;
        ++file_list_generation_;
        FileList().Items().Clear();
        update_preview_navigation_ui();
        present_file(0, kind);
        schedule_gallery_preloads();
    }

    void MainWindow::HandleGalleryResponse(std::string_view payload)
    {
        using namespace winrt::Windows::Data::Json;
        try
        {
            const auto root = JsonObject::Parse(winrt::to_hstring(payload));
            const std::wstring operation = root.GetNamedString(L"operation").c_str();
            const auto request_id = parse_u64(root.GetNamedString(L"requestId"));
            const auto session_id = parse_u64(root.GetNamedString(L"sessionId"));
            if (!request_id || !session_id)
            {
                return;
            }
            const bool success = root.GetNamedBoolean(L"success");
            const std::wstring error = root.GetNamedString(L"error", L"").c_str();
            if (operation == L"close")
            {
                return;
            }
            const bool current_request =
                (operation == L"open" && *request_id == gallery_open_request_id_) ||
                (operation == L"page" && *request_id == gallery_page_request_id_) ||
                ((operation == L"select" || operation == L"navigate") &&
                 *request_id == gallery_select_request_id_);
            if (!current_request || gallery_mode_ == GalleryMode::inactive)
            {
                return;
            }
            if (!success)
            {
                if ((operation == L"select" || operation == L"page") &&
                    error == L"stale")
                {
                    open_gallery(true);
                    return;
                }
                leave_gallery(false, false);
                show_preview_notice(L"GalleryUnavailableNotice");
                return;
            }

            if (operation == L"open")
            {
                gallery_session_id_ = *session_id;
                gallery_total_count_ = static_cast<std::uint32_t>(root.GetNamedNumber(L"totalCount"));
                gallery_total_known_ = root.GetNamedBoolean(L"totalKnown", true);
                gallery_current_index_ = static_cast<std::uint32_t>(root.GetNamedNumber(L"currentIndex"));
                gallery_desired_index_ = gallery_current_index_;
                gallery_mode_ = GalleryMode::active;
                update_title_text();
            }
            else if (*session_id != gallery_session_id_)
            {
                return;
            }

            if (operation == L"open" || operation == L"page" || operation == L"navigate")
            {
                if (operation == L"navigate")
                {
                    gallery_items_.clear();
                }
                const auto page_start = static_cast<std::uint32_t>(root.GetNamedNumber(L"pageStart"));
                const auto items = root.GetNamedArray(L"items");
                for (std::uint32_t offset = 0; offset < items.Size(); ++offset)
                {
                    const auto object = items.GetObjectAt(offset);
                    const auto size = parse_u64(object.GetNamedString(L"size"));
                    const auto creation_time = parse_u64(object.GetNamedString(L"creationTime"));
                    const auto last_write_time = parse_u64(object.GetNamedString(L"lastWriteTime"));
                    if (!size || !creation_time || !last_write_time)
                    {
                        continue;
                    }
                    glance::app::PreviewFile file;
                    file.display_name = object.GetNamedString(L"displayName").c_str();
                    file.path = object.GetNamedString(L"path").c_str();
                    file.parsing_name = object.GetNamedString(L"parsingName").c_str();
                    file.size = *size;
                    file.creation_time = *creation_time;
                    file.last_write_time = *last_write_time;
                    file.attributes = static_cast<std::uint32_t>(object.GetNamedNumber(L"attributes"));
                    file.is_filesystem = object.GetNamedBoolean(L"isFilesystem");
                    file.is_cloud_placeholder = object.GetNamedBoolean(L"isCloudPlaceholder");
                    const auto item_index = static_cast<std::uint32_t>(
                        object.GetNamedNumber(L"index", page_start + offset));
                    gallery_items_[item_index] = std::move(file);
                }
                if (operation == L"open" && gallery_pending_navigation_steps_ != 0)
                {
                    const int steps = std::exchange(gallery_pending_navigation_steps_, 0);
                    navigate_gallery(steps);
                }
                else if (gallery_page_select_after_load_ && gallery_pending_target_ &&
                    gallery_items_.contains(*gallery_pending_target_))
                {
                    gallery_page_select_after_load_ = false;
                    request_gallery_selection(*gallery_pending_target_);
                }
                else
                {
                    schedule_gallery_preloads();
                }
                if (operation != L"navigate")
                {
                    return;
                }
            }

            if (operation == L"select" || operation == L"navigate")
            {
                const auto index = static_cast<std::uint32_t>(root.GetNamedNumber(L"currentIndex"));
                const auto item = gallery_items_.find(index);
                if (item == gallery_items_.end())
                {
                    request_gallery_page(index);
                    return;
                }
                gallery_current_index_ = index;
                gallery_desired_index_ = index;
                gallery_pending_target_.reset();
                gallery_pending_navigation_steps_ = 0;
                apply_gallery_file(index, item->second);
            }
        }
        catch (...)
        {
        }
    }

    void MainWindow::HandleGalleryDisconnect()
    {
        if (gallery_mode_ == GalleryMode::inactive)
        {
            return;
        }
        leave_gallery(false, false);
        show_preview_notice(L"GalleryUnavailableNotice");
    }

    void MainWindow::update_title_text()
    {
        TitleText().Text(current_index_ < files_.size() ? files_[current_index_].display_name : L"");
        update_gallery_controls();
    }

    std::wstring MainWindow::gallery_image_cache_key(
        const glance::app::PreviewFile& file) const
    {
        auto path = file.path;
        std::ranges::transform(
            path,
            path.begin(),
            [](wchar_t value) { return std::towlower(value); });
        return path + L"\n" + std::to_wstring(file.size) + L"\n" +
            std::to_wstring(file.last_write_time);
    }

    void MainWindow::cancel_gallery_preloads() noexcept
    {
        ++gallery_preload_generation_;
        for (const auto& operation : gallery_preload_operations_)
        {
            try
            {
                if (operation != nullptr &&
                    operation.Status() == Windows::Foundation::AsyncStatus::Started)
                {
                    operation.Cancel();
                }
            }
            catch (...)
            {
            }
        }
        gallery_preload_operations_.clear();
    }

    Windows::Foundation::IAsyncAction MainWindow::preload_gallery_image_async(
        glance::app::PreviewFile file,
        std::uint64_t generation)
    {
        constexpr std::uint64_t cache_entry_budget = 32ULL * 1024ULL * 1024ULL;
        const auto lifetime = get_strong();
        auto cancellation = co_await winrt::get_cancellation_token();
        cancellation.enable_propagation();
        try
        {
            const double raster_scale = lifetime->ImagePanel().XamlRoot() != nullptr
                ? lifetime->ImagePanel().XamlRoot().RasterizationScale()
                : 1.0;
            const double viewport_extent = std::max(
                lifetime->ImageScroller().ActualWidth(),
                lifetime->ImageScroller().ActualHeight()) * raster_scale;
            const auto storage_file = co_await Windows::Storage::StorageFile::GetFileFromPathAsync(file.path);
            const auto properties = co_await storage_file.Properties().GetImagePropertiesAsync();
            if (cancellation() || properties.Width() == 0 || properties.Height() == 0)
            {
                co_return;
            }

            const double width = properties.Width();
            const double height = properties.Height();
            const double memory_scale = std::min(
                1.0,
                std::sqrt(
                    static_cast<double>(cache_entry_budget / 4ULL) /
                    (width * height)));
            const double viewport_scale = viewport_extent > 0
                ? std::min(1.0, viewport_extent / std::max(width, height))
                : memory_scale;
            const double decode_scale = std::min(memory_scale, viewport_scale);
            const auto decode_width = std::max(
                1U,
                static_cast<std::uint32_t>(std::llround(width * decode_scale)));
            const auto decode_height = std::max(
                1U,
                static_cast<std::uint32_t>(std::llround(height * decode_scale)));

            Microsoft::UI::Xaml::Media::Imaging::BitmapImage bitmap;
            if (decode_width < properties.Width())
            {
                bitmap.DecodePixelWidth(static_cast<int>(decode_width));
            }
            const auto stream = co_await storage_file.OpenReadAsync();
            co_await bitmap.SetSourceAsync(stream);
            if (cancellation() || generation != lifetime->gallery_preload_generation_ ||
                lifetime->gallery_mode_ != GalleryMode::active ||
                lifetime->gallery_media_kind_ !=
                    glance::contracts::components::GalleryMediaKind::image)
            {
                co_return;
            }
            GalleryImageCacheEntry entry;
            entry.file = std::move(file);
            entry.bitmap = std::move(bitmap);
            entry.pixel_width = properties.Width();
            entry.pixel_height = properties.Height();
            entry.decoded_bytes = static_cast<std::uint64_t>(decode_width) *
                decode_height * 4ULL;
            lifetime->gallery_image_cache_[lifetime->gallery_image_cache_key(entry.file)] =
                std::move(entry);
        }
        catch (const hresult_canceled&)
        {
        }
        catch (...)
        {
        }
    }

    void MainWindow::schedule_gallery_preloads()
    {
        cancel_gallery_preloads();
        if (gallery_mode_ != GalleryMode::active || gallery_total_count_ <= 1 ||
            gallery_media_kind_ !=
                glance::contracts::components::GalleryMediaKind::image)
        {
            return;
        }

        std::array<std::uint32_t, 2> neighbors{};
        std::size_t neighbor_count{};
        if (!gallery_total_known_)
        {
            for (const auto& [index, file] : gallery_items_)
            {
                static_cast<void>(file);
                if (index != gallery_current_index_ && neighbor_count < neighbors.size())
                {
                    neighbors[neighbor_count++] = index;
                }
            }
        }
        else if (gallery_current_index_ > 0)
        {
            neighbors[neighbor_count++] = gallery_current_index_ - 1;
        }
        else if (loop_gallery_enabled_)
        {
            neighbors[neighbor_count++] = gallery_total_count_ - 1;
        }
        if (gallery_total_known_ && gallery_current_index_ + 1 < gallery_total_count_)
        {
            neighbors[neighbor_count++] = gallery_current_index_ + 1;
        }
        else if (gallery_total_known_ && loop_gallery_enabled_)
        {
            neighbors[neighbor_count++] = 0;
        }
        const auto active_neighbors = std::span(neighbors).first(neighbor_count);
        for (const auto index : active_neighbors)
        {
            if (!gallery_items_.contains(index))
            {
                request_gallery_page(index, false);
                return;
            }
        }

        std::unordered_set<std::wstring> retained_keys;
        if (const auto current = gallery_items_.find(gallery_current_index_);
            current != gallery_items_.end() &&
            glance::app::resolve_preview_kind(current->second.path) ==
                glance::app::PreviewKind::image)
        {
            retained_keys.insert(gallery_image_cache_key(current->second));
        }
        for (const auto index : active_neighbors)
        {
            const auto& file = gallery_items_.at(index);
            if (glance::app::resolve_preview_kind(file.path) ==
                glance::app::PreviewKind::image)
            {
                retained_keys.insert(gallery_image_cache_key(file));
            }
        }
        std::erase_if(gallery_image_cache_, [&retained_keys](const auto& item) {
            return !retained_keys.contains(item.first);
        });

        const auto generation = gallery_preload_generation_;
        std::unordered_set<std::wstring> scheduled;
        for (const auto index : active_neighbors)
        {
            const auto& file = gallery_items_.at(index);
            if (glance::app::resolve_preview_kind(file.path) !=
                glance::app::PreviewKind::image)
            {
                continue;
            }
            const auto key = gallery_image_cache_key(file);
            if (gallery_image_cache_.contains(key) || !scheduled.insert(key).second)
            {
                continue;
            }
            gallery_preload_operations_.push_back(
                preload_gallery_image_async(file, generation));
        }
    }

    void MainWindow::ApplyAppearancePreferences()
    {
        const auto preferences = glance::app::load_appearance_preferences();
        RootGrid().RequestedTheme(glance::app::element_theme(preferences.theme));
        if (preferences.acrylic_enabled && glance::app::acrylic_material_supported())
        {
            if (acrylic_backdrop_ == nullptr)
            {
                acrylic_backdrop_ = glance::app::WindowAcrylicBackdrop::create(
                    *this,
                    RootGrid(),
                    true,
                    preferences.acrylic_opacity_percent);
            }
            else
            {
                acrylic_backdrop_->set_opacity(preferences.acrylic_opacity_percent);
            }
        }
        else
        {
            acrylic_backdrop_.reset();
        }
        const bool acrylic_enabled = acrylic_backdrop_ != nullptr;
        acrylic_enabled_ = acrylic_enabled;
        apply_background_surfaces(acrylic_enabled_);
        if (text_editor_ != nullptr)
        {
            text_editor_->set_preferences(
                text_preferences_,
                syntax_highlighting_,
                RootGrid().ActualTheme() == ElementTheme::Dark);
        }
        refresh_realized_json_rows();
        if (current_text_markdown_ && !current_text_has_more_ && !current_text_.empty())
        {
            render_markdown();
        }
        if (native_preview_surface_ != nullptr && native_preview_ready_)
        {
            update_native_preview_visuals_async(
                native_preview_surface_,
                native_preview_visuals(RootGrid().ActualTheme()));
        }
    }

    void MainWindow::apply_background_surfaces(bool acrylic_enabled)
    {
        if (acrylic_enabled)
        {
            const auto transparent = Media::SolidColorBrush(
                Windows::UI::Color{ 0, 0, 0, 0 });
            RootGrid().Background(transparent);
            const auto overlay = Application::Current().Resources().Lookup(
                box_value(L"AcrylicInAppFillColorBaseBrush")).as<Media::Brush>();
            TextLoadingOverlay().Background(overlay);
            PasswordPromptOverlay().Background(overlay);
        }
        else
        {
            RootGrid().ClearValue(Controls::Panel::BackgroundProperty());
            TextLoadingOverlay().ClearValue(Controls::Panel::BackgroundProperty());
            PasswordPromptOverlay().ClearValue(Controls::Panel::BackgroundProperty());
        }
        update_media_surface_background();
        update_fullscreen_chrome_surfaces();
    }

    void MainWindow::update_media_surface_background()
    {
        if (acrylic_enabled_)
        {
            MediaPanel().Background(Media::SolidColorBrush(
                Windows::UI::Color{ 0, 0, 0, 0 }));
        }
        else if (media_is_audio_)
        {
            MediaPanel().ClearValue(Panel::BackgroundProperty());
        }
        else
        {
            MediaPanel().Background(Media::SolidColorBrush(
                Windows::UI::Color{ 255, 0, 0, 0 }));
        }
    }

    void MainWindow::ApplyLocalizedResources()
    {
        update_text_search_labels();
        if (component_view_registration_ && component_view_session_)
            component_view_registration_->api.set_language(component_view_session_,
                glance::app::current_ui_language().c_str());
        const auto set_tooltip = [](const auto& control, wchar_t const* key) {
            ToolTipService::SetToolTip(control, box_value(glance::app::localize(key)));
        };

        set_tooltip(TopmostButton(), L"TopmostButton.ToolTipService.ToolTip");
        set_tooltip(PinButton(), L"PinButton.ToolTipService.ToolTip");
        set_tooltip(BackButton(), L"BackButton.ToolTipService.ToolTip");
        set_tooltip(ClosePreviewButton(), L"ClosePreviewButton.ToolTipService.ToolTip");
        update_fullscreen_button();
        update_preview_mode_button();
        set_tooltip(
            GenericAdvancedInfoButton(),
            L"GenericAdvancedInfoButton.ToolTipService.ToolTip");
        LoadCloudFileText().Text(glance::app::localize(L"LoadCloudFileText.Text"));
        TextSelectionCopyButton().Content(box_value(glance::app::localize(L"TextSelectionCopyButton.Content")));
        PreviewAsIdentifiedFormatText().Text(glance::app::localize(L"PreviewAsIdentifiedFormatText.Text"));
        MarkdownPreviewButton().Content(box_value(
            glance::app::localize(L"MarkdownPreviewButton.Content")));
        MarkdownCodeButton().Content(box_value(
            glance::app::localize(L"MarkdownCodeButton.Content")));
        JsonTreeButton().Content(box_value(
            glance::app::localize(L"JsonTreeButton.Content")));
        JsonRawButton().Content(box_value(
            glance::app::localize(L"JsonRawButton.Content")));
        update_csv_labels();
        JsonExpandAllButton().Content(box_value(
            glance::app::localize(L"JsonExpandAllButton.Content")));
        const std::array depth_buttons{
            JsonDepth1Button(),
            JsonDepth2Button(),
            JsonDepth3Button(),
            JsonDepth4Button(),
            JsonDepth5Button(),
        };
        for (std::size_t index = 0; index < depth_buttons.size(); ++index)
        {
            ToolTipService::SetToolTip(
                depth_buttons[index],
                box_value(glance::app::localize_format(
                    L"JsonDepthButtonTooltipFormat",
                    { std::to_wstring(index + 1) })));
        }
        set_tooltip(JsonExpandAllButton(), L"JsonExpandAllButtonTooltip");
        JsonParsingText().Text(glance::app::localize(L"JsonParsingText"));
        update_json_statistics();
        if (TextLoadingOverlay().Visibility() == Visibility::Visible)
        {
            TextLoadingText().Text(glance::app::localize(L"Loading"));
        }
        if (current_kind_ == glance::app::PreviewKind::component &&
            current_index_ < files_.size() &&
            component_loading_language_ != glance::app::current_ui_language())
        {
            ComponentLoadingText().Visibility(Visibility::Collapsed);
            refresh_component_loading_text_async(
                files_[current_index_].path,
                content_generation_);
        }
        for (const auto& notice : preview_notices_)
        {
            if (!notice.resource_key.empty()) notice.bar.Message(glance::app::localize(notice.resource_key));
            if (!notice.title_key.empty()) notice.bar.Title(glance::app::localize(notice.title_key));
        }
        set_tooltip(MediaPlayPauseButton(), L"MediaPlayPauseButton.ToolTipService.ToolTip");
        set_tooltip(MediaMuteButton(), L"MediaMuteButton.ToolTipService.ToolTip");
        set_tooltip(GalleryModeButton(), L"GalleryModeButton.ToolTipService.ToolTip");
        set_tooltip(PreviousPdfButton(), L"PreviousPdfButton.ToolTipService.ToolTip");
        set_tooltip(NextPdfButton(), L"NextPdfButton.ToolTipService.ToolTip");
        set_tooltip(PdfThumbnailsButton(), L"PdfThumbnailsButton.ToolTipService.ToolTip");
        set_tooltip(PdfOutlineButton(), L"PdfOutlineButton.ToolTipService.ToolTip");
        PasswordPromptTitle().Text(glance::app::localize(L"PasswordPromptTitle"));
        PasswordPromptInput().PlaceholderText(
            glance::app::localize(L"PasswordPromptInput.PlaceholderText"));
        PasswordPromptSubmitButton().Content(
            box_value(glance::app::localize(L"PasswordPromptSubmitButton.Content")));
        update_archive_header_state();
        EncodingMenu().Items().Clear();
        for (const auto& descriptor : glance::app::text_encodings)
        {
            if (descriptor.encoding == glance::app::TextEncoding::gb2312)
                EncodingMenu().Items().Append(MenuFlyoutSeparator{});
            MenuFlyoutItem item;
            item.Text(glance::app::localize(descriptor.label_key));
            item.Tag(box_value(static_cast<std::int32_t>(descriptor.encoding)));
            item.IsTabStop(false);
            item.AllowFocusOnInteraction(false);
            item.Click({this, &MainWindow::EncodingOption_Click});
            EncodingMenu().Items().Append(item);
        }
        set_tooltip(SyntaxHighlightButton(), L"SyntaxHighlightButton.ToolTipService.ToolTip");
        set_tooltip(TextMonitorButton(), L"TextMonitorButton.ToolTipService.ToolTip");
        set_tooltip(ImageZoomButton(), L"ImageZoomButton.ToolTipService.ToolTip");
        ImageZoomLabel().Text(glance::app::localize(L"ImageZoomLabel.Text"));
        set_tooltip(RotateButton(), L"RotateButton.ToolTipService.ToolTip");
        set_tooltip(FlipButton(), L"FlipButton.ToolTipService.ToolTip");
        set_tooltip(ImageExifButton(), L"ImageExifButton.ToolTipService.ToolTip");
        set_tooltip(WordWrapButton(), L"WordWrapButton.ToolTipService.ToolTip");
        set_tooltip(CopyPathButton(), L"CopyPathButton.ToolTipService.ToolTip");
        set_tooltip(OpenDefaultButton(), L"OpenDefaultButton.ToolTipService.ToolTip");
        set_tooltip(OpenFolderButton(), L"OpenFolderButton.ToolTipService.ToolTip");
        if (files_.empty())
        {
            EncodingSelector().Content(box_value(glance::app::localize(L"EncodingSelector.Content")));
        }
        update_line_number_visibility();
        FileListCountText().Text(glance::app::localize_format(L"ItemCount", {std::to_wstring(files_.size())}));
        update_preview_navigation_ui();
        update_generic_file_metadata();
        update_gallery_controls();
        if (current_kind_ == glance::app::PreviewKind::generic) update_generic_information();
        update_footer_metadata();
        refresh_realized_json_rows();
        rebuild_component_contributions();
    }

    void MainWindow::ApplyTextPreferences()
    {
        apply_text_preferences();
        if (current_kind_ == glance::app::PreviewKind::text ||
            current_kind_ == glance::app::PreviewKind::markdown ||
            current_kind_ == glance::app::PreviewKind::web)
        {
            update_text_layout();
        }
        refresh_realized_json_rows();
        schedule_text_monitor();
    }

    void MainWindow::update_archive_header_state()
    {
        const std::array buttons{
            ArchiveNameHeaderButton(),
            ArchiveTypeHeaderButton(),
            ArchiveModifiedHeaderButton(),
            ArchiveSizeHeaderButton(),
        };
        const std::array glyphs{
            ArchiveNameSortGlyph(),
            ArchiveTypeSortGlyph(),
            ArchiveModifiedSortGlyph(),
            ArchiveSizeSortGlyph(),
        };
        const std::array headers{
            ArchiveNameHeader(),
            ArchiveTypeHeader(),
            ArchiveThirdHeader(),
            ArchiveFourthHeader(),
        };

        active_file_directory_columns_.clear();
        if (!archive_preview_is_directory_ &&
            !active_file_directory_descriptor_.columns.empty())
        {
            std::vector<ArchiveColumnSpec> columns;
            const auto count = std::min<std::size_t>(
                active_file_directory_descriptor_.columns.size(),
                buttons.size());
            columns.reserve(count);
            for (std::size_t index = 0; index < count; ++index)
            {
                const auto& column = active_file_directory_descriptor_.columns[index];
                active_file_directory_columns_.push_back(
                    static_cast<std::uint32_t>(index));
                columns.push_back(ArchiveColumnSpec{
                    .kind = ArchiveColumnKind::name,
                    .width = index == 0
                        ? 0.0
                        : static_cast<double>(column.width == 0 ? 110 : column.width) });
                headers[index].Text(column.title);
                buttons[index].Visibility(Visibility::Visible);
                buttons[index].HorizontalContentAlignment(
                    column.alignment ==
                            glance::contracts::components::FileDirectoryAlignment::right
                        ? HorizontalAlignment::Right
                        : HorizontalAlignment::Left);
            }
            for (std::size_t index = count; index < buttons.size(); ++index)
            {
                buttons[index].Visibility(Visibility::Collapsed);
            }
            configure_archive_columns(ArchiveHeaderGrid(), columns);
        }
        else
        {
            const auto columns = archive_columns(
                archive_preview_is_directory_,
                archive_entry_compressed_size_available_);
            configure_archive_columns(ArchiveHeaderGrid(), columns);
            ArchiveNameHeader().Text(glance::app::localize(L"ArchiveNameHeader.Text"));
            ArchiveTypeHeader().Text(glance::app::localize(L"ArchiveTypeHeader.Text"));
            ArchiveThirdHeader().Text(glance::app::localize(
                archive_preview_is_directory_
                    ? L"ArchiveModifiedHeader.Text"
                    : archive_entry_compressed_size_available_
                        ? L"ArchiveCompressedSizeHeader"
                        : L"ArchiveOriginalSizeHeader"));
            ArchiveFourthHeader().Text(glance::app::localize(
                archive_preview_is_directory_
                    ? L"ArchiveSizeHeader.Text"
                    : L"ArchiveOriginalSizeHeader"));
            ArchiveModifiedHeaderButton().HorizontalContentAlignment(
                archive_preview_is_directory_
                    ? HorizontalAlignment::Left
                    : HorizontalAlignment::Right);
            for (std::size_t index = 0; index < buttons.size(); ++index)
            {
                buttons[index].Visibility(
                    index < columns.size() ? Visibility::Visible : Visibility::Collapsed);
            }
        }

        for (const auto& button : buttons)
        {
            const bool interactive =
                archive_preview_is_directory_ && button.Visibility() == Visibility::Visible;
            button.IsHitTestVisible(interactive);
            button.IsTabStop(false);
            button.AllowFocusOnInteraction(false);
        }
        for (const auto& glyph : glyphs)
        {
            glyph.Visibility(Visibility::Collapsed);
        }
        FolderEntryList().Visibility(
            archive_preview_is_directory_ ? Visibility::Visible : Visibility::Collapsed);
        ArchiveEntryTree().Visibility(
            archive_preview_is_directory_ ? Visibility::Collapsed : Visibility::Visible);
        if (!archive_preview_is_directory_)
        {
            return;
        }

        const auto field_index = static_cast<std::size_t>(folder_preview_preferences_.sort_field);
        if (field_index < glyphs.size())
        {
            glyphs[field_index].Glyph(folder_preview_preferences_.ascending ? L"\xE70E" : L"\xE70D");
            glyphs[field_index].Visibility(Visibility::Visible);
        }
    }

    void MainWindow::ApplyFooterPreferences()
    {
        footer_preferences_ = glance::app::load_footer_preferences();
        if (glance::app::footer_field_enabled(
                footer_preferences_, glance::app::FooterField::media_info) &&
            current_index_ < files_.size())
        {
            if (current_kind_ == glance::app::PreviewKind::image &&
                image_bits_per_pixel_ == 0)
            {
                load_image_media_info_async(files_[current_index_].path, content_generation_);
            }
            else if (current_kind_ == glance::app::PreviewKind::media &&
                     media_playback_item_ != nullptr)
            {
                update_media_playback_metadata(
                    media_playback_item_,
                    media_playback_generation_);
            }
        }
        update_footer_metadata();
        request_footer_access_if_needed();
    }

    void MainWindow::ApplyWindowPreferences()
    {
        const auto preferences = glance::app::load_window_preferences();
        double_click_fullscreen_enabled_ = preferences.double_click_fullscreen;
        right_click_close_enabled_ = preferences.right_click_close;
        update_preview_navigation_hook(visible_ && (right_click_close_enabled_ ||
            !preview_navigation_.empty() || !preview_forward_navigation_.empty()));
        try
        {
            if (web_preview_ != nullptr)
            {
                if (const auto core = web_preview_.CoreWebView2())
                {
                    core.PostWebMessageAsString(
                        double_click_fullscreen_enabled_
                            ? web_double_click_fullscreen_enabled
                            : web_double_click_fullscreen_disabled);
                }
            }
        }
        catch (...)
        {
        }
    }

    void MainWindow::SetXamlModalOverlayActive(bool active) noexcept
    {
        if (xaml_modal_overlay_active_ == active)
        {
            return;
        }
        xaml_modal_overlay_active_ = active;
        update_text_editor_visibility();
        try
        {
            update_gallery_controls();
            if (web_preview_ != nullptr)
            {
                web_preview_.Visibility(
                    active ? Visibility::Collapsed : Visibility::Visible);
            }
        }
        catch (...)
        {
        }
        update_native_preview_visibility();
    }

    void MainWindow::configure_window()
    {
        glance::contracts::log_event(L"Resolving the native window handle.");
        const auto window_native = this->try_as<::IWindowNative>();
        check_hresult(window_native->get_WindowHandle(&window_));

        if (const HICON icon = LoadIconW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(IDI_GLANCE_APP)))
        {
            SendMessageW(window_, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(icon));
            SendMessageW(window_, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(icon));
        }

        glance::contracts::log_event(L"Applying native window styles.");
        LONG_PTR extended_style = GetWindowLongPtrW(window_, GWL_EXSTYLE);
        extended_style |= WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW;
        SetWindowLongPtrW(window_, GWL_EXSTYLE, extended_style);

        LONG_PTR window_style = GetWindowLongPtrW(window_, GWL_STYLE);
        window_style &= ~(WS_SYSMENU | WS_MINIMIZEBOX);
        SetWindowLongPtrW(window_, GWL_STYLE, window_style);
        SetWindowSubclass(window_, window_subclass, 1, reinterpret_cast<DWORD_PTR>(this));

        if (const auto presenter = AppWindow().Presenter().try_as<Microsoft::UI::Windowing::OverlappedPresenter>())
        {
            presenter.IsMinimizable(false);
            presenter.IsMaximizable(true);
            presenter.SetBorderAndTitleBar(true, false);
        }

        glance::contracts::log_event(L"Enabling the custom title bar.");
        ExtendsContentIntoTitleBar(true);
        glance::contracts::log_event(L"Assigning the title bar drag region.");
        SetTitleBar(TitleBarDragRegion());
        glance::contracts::log_event(L"Refreshing the native window frame.");
        SetWindowPos(
            window_,
            nullptr,
            0,
            0,
            0,
            0,
            SWP_FRAMECHANGED | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
        glance::contracts::log_event(L"Assigning the window title.");
        const std::wstring window_title = glance::app::localize(L"AppName");
        SetWindowTextW(window_, window_title.c_str());
    }

    void MainWindow::set_fullscreen(bool enabled) noexcept
    {
        if (window_ == nullptr || fullscreen_ == enabled)
        {
            update_fullscreen_button();
            return;
        }

        if (enabled)
        {
            fullscreen_restore_placement_ = WINDOWPLACEMENT{ sizeof(WINDOWPLACEMENT) };
            fullscreen_restore_placement_valid_ =
                GetWindowPlacement(window_, &fullscreen_restore_placement_) != FALSE;
            try
            {
                AppWindow().SetPresenter(
                    Microsoft::UI::Windowing::AppWindowPresenterKind::FullScreen);
            }
            catch (const hresult_error& error)
            {
                glance::contracts::log_event(
                    L"Unable to enter full screen: " + std::wstring(error.message()));
                fullscreen_restore_placement_valid_ = false;
                update_fullscreen_button();
                return;
            }

            fullscreen_ = true;
            Grid::SetRow(PreviewContentHost(), 0);
            Grid::SetRowSpan(PreviewContentHost(), 3);
            update_fullscreen_chrome_surfaces();
            set_fullscreen_chrome_visibility(false, false);
            fullscreen_title_hover_tick_ = 0;
            fullscreen_footer_hover_tick_ = 0;
            if (fullscreen_chrome_timer_ != nullptr)
            {
                fullscreen_chrome_timer_.Start();
            }
        }
        else
        {
            try
            {
                AppWindow().SetPresenter(
                    Microsoft::UI::Windowing::AppWindowPresenterKind::Default);
                if (const auto presenter = AppWindow().Presenter().try_as<
                        Microsoft::UI::Windowing::OverlappedPresenter>())
                {
                    presenter.IsMinimizable(false);
                    presenter.IsMaximizable(true);
                    presenter.SetBorderAndTitleBar(true, false);
                }
            }
            catch (const hresult_error& error)
            {
                glance::contracts::log_event(
                    L"Unable to exit full screen: " + std::wstring(error.message()));
                update_fullscreen_button();
                return;
            }

            fullscreen_ = false;
            if (fullscreen_chrome_timer_ != nullptr)
            {
                fullscreen_chrome_timer_.Stop();
            }
            Grid::SetRow(PreviewContentHost(), 1);
            Grid::SetRowSpan(PreviewContentHost(), 1);
            set_fullscreen_chrome_visibility(true, true);
            update_fullscreen_chrome_surfaces();

            if (fullscreen_restore_placement_valid_)
            {
                auto placement = fullscreen_restore_placement_;
                if (!visible_)
                {
                    placement.showCmd = SW_HIDE;
                }
                static_cast<void>(SetWindowPlacement(window_, &placement));
            }
            fullscreen_restore_placement_valid_ = false;
            set_topmost(topmost_);
        }

        update_fullscreen_button();
        queue_native_surface_occlusion_update();
        static_cast<void>(DispatcherQueue().TryEnqueue([weak = get_weak()] {
            if (const auto self = weak.get())
            {
                self->update_text_editor_bounds();
                self->update_native_preview_bounds();
            }
        }));
    }

    void MainWindow::update_fullscreen_button()
    {
        FullscreenButton().IsChecked(fullscreen_);
        FullscreenIcon().Glyph(fullscreen_ ? L"\xE73F" : L"\xE740");
        ToolTipService::SetToolTip(
            FullscreenButton(),
            box_value(glance::app::localize(
                fullscreen_ ? L"ExitFullscreenToolTip" : L"EnterFullscreenToolTip")));
    }

    void MainWindow::update_fullscreen_chrome_surfaces()
    {
        if (!fullscreen_)
        {
            PreviewTitleBar().ClearValue(Panel::BackgroundProperty());
            PreviewFooterBar().ClearValue(Panel::BackgroundProperty());
            return;
        }

        const auto brush = acrylic_enabled_
            ? Application::Current().Resources().Lookup(
                box_value(L"AcrylicInAppFillColorBaseBrush")).as<Media::Brush>()
            : RootGrid().Background();
        PreviewTitleBar().Background(brush);
        PreviewFooterBar().Background(brush);
    }

    void MainWindow::set_fullscreen_chrome_visibility(
        bool title_visible,
        bool footer_visible)
    {
        if (!fullscreen_)
        {
            title_visible = true;
            footer_visible = true;
        }
        if (fullscreen_title_visible_ == title_visible &&
            fullscreen_footer_visible_ == footer_visible)
        {
            return;
        }

        fullscreen_title_visible_ = title_visible;
        fullscreen_footer_visible_ = footer_visible;
        PreviewTitleBar().Opacity(title_visible ? 1.0 : 0.0);
        PreviewTitleBar().IsHitTestVisible(title_visible);
        PreviewFooterBar().Opacity(footer_visible ? 1.0 : 0.0);
        PreviewFooterBar().IsHitTestVisible(footer_visible);
        queue_native_surface_occlusion_update();
        update_native_preview_occlusions();
    }

    void MainWindow::update_fullscreen_chrome() noexcept
    {
        if (!fullscreen_ || window_ == nullptr)
        {
            return;
        }

        const ULONGLONG now = GetTickCount64();
        POINT cursor{};
        RECT client{};
        bool cursor_over_window = false;
        if (GetCursorPos(&cursor) && GetClientRect(window_, &client))
        {
            const HWND target = WindowFromPoint(cursor);
            cursor_over_window = target == window_ ||
                (target != nullptr &&
                    (IsChild(window_, target) ||
                     GetAncestor(target, GA_ROOTOWNER) == window_));
            if (cursor_over_window)
            {
                ScreenToClient(window_, &cursor);
                const int dpi = static_cast<int>(GetDpiForWindow(window_));
                const int edge = MulDiv(fullscreen_edge_reveal_dips, dpi, 96);
                const int title_height = MulDiv(fullscreen_title_height_dips, dpi, 96);
                const int footer_height = MulDiv(fullscreen_footer_height_dips, dpi, 96);
                const bool inside = cursor.x >= client.left && cursor.x < client.right &&
                    cursor.y >= client.top && cursor.y < client.bottom;
                if (inside &&
                    cursor.y <= (fullscreen_title_visible_ ? title_height : edge))
                {
                    fullscreen_title_hover_tick_ = now;
                }
                if (inside &&
                    cursor.y >= client.bottom -
                        (fullscreen_footer_visible_ ? footer_height : edge))
                {
                    fullscreen_footer_hover_tick_ = now;
                }
            }
        }

        const bool title_visible = fullscreen_title_hover_tick_ != 0 &&
            now - fullscreen_title_hover_tick_ <= fullscreen_chrome_hide_delay_ms;
        const bool footer_visible = fullscreen_footer_hover_tick_ != 0 &&
            now - fullscreen_footer_hover_tick_ <= fullscreen_chrome_hide_delay_ms;
        set_fullscreen_chrome_visibility(title_visible, footer_visible);
    }

    bool MainWindow::handle_preview_content_double_click()
    {
        if (!glance::app::can_toggle_preview_fullscreen(
                visible_,
                double_click_fullscreen_enabled_,
                password_prompt_target_ != PasswordPromptTarget::none,
                fullscreen_toggle_pending_))
        {
            return false;
        }

        fullscreen_toggle_pending_ = true;
        const bool queued = DispatcherQueue().TryEnqueue([weak = get_weak()] {
            if (const auto self = weak.get())
            {
                self->fullscreen_toggle_pending_ = false;
                if (self->visible_ && self->double_click_fullscreen_enabled_ &&
                    self->password_prompt_target_ == PasswordPromptTarget::none)
                {
                    self->set_fullscreen(!self->fullscreen_);
                }
            }
        });
        if (!queued)
        {
            fullscreen_toggle_pending_ = false;
        }
        return queued;
    }

    bool MainWindow::is_interactive_preview_source(IInspectable const& source)
    {
        auto current = source.try_as<DependencyObject>();
        const auto host = PreviewContentHost();
        while (current != nullptr && get_abi(current) != get_abi(host))
        {
            if (current == FileListResizeHandle() || current == GalleryProgressPanel() ||
                current.try_as<Controls::Primitives::ButtonBase>() != nullptr ||
                current.try_as<Controls::Primitives::RangeBase>() != nullptr ||
                current.try_as<Controls::Primitives::SelectorItem>() != nullptr ||
                current.try_as<TextBox>() != nullptr ||
                current.try_as<PasswordBox>() != nullptr ||
                current.try_as<RichEditBox>() != nullptr ||
                current.try_as<ToggleSwitch>() != nullptr ||
                current.try_as<TreeViewItem>() != nullptr)
            {
                return true;
            }
            current = Media::VisualTreeHelper::GetParent(current);
        }
        return false;
    }

    LRESULT CALLBACK MainWindow::window_subclass(
        HWND window,
        UINT message,
        WPARAM wparam,
        LPARAM lparam,
        UINT_PTR,
        DWORD_PTR reference_data) noexcept
    {
        auto* self = reinterpret_cast<MainWindow*>(reference_data);
        if (self && (message == WM_KEYDOWN || message == WM_SYSKEYDOWN))
        {
            try { if (self->handle_text_search_key(wparam)) return 0; }
            catch (...) { glance::contracts::log_event(L"Search keyboard handling failed."); }
        }
        if (message == WM_APPCOMMAND && self != nullptr)
        {
            const auto command = GET_APPCOMMAND_LPARAM(lparam);
            if (command == APPCOMMAND_BROWSER_BACKWARD || command == APPCOMMAND_BROWSER_FORWARD)
            {
                try
                {
                    POINT point{};
                    if (GET_DEVICE_LPARAM(lparam) == FAPPCOMMAND_MOUSE &&
                        (!GetCursorPos(&point) || !self->is_preview_content_point(point)))
                        return DefSubclassProc(window, message, wparam, lparam);
                    if (self->queue_preview_history_navigation(command == APPCOMMAND_BROWSER_FORWARD))
                        return TRUE;
                }
                catch (...) {}
            }
        }
        if (message == WM_MOUSEACTIVATE)
        {
            if (self == nullptr || !self->input_activation_enabled_)
            {
                return MA_NOACTIVATE;
            }
            if (self->password_prompt_target_ != PasswordPromptTarget::none && !self->password_prompt_focused_)
            {
                self->password_prompt_focused_ = true;
                self->update_state();
            }
            return MA_ACTIVATE;
        }
        if (message == WM_ACTIVATE && self != nullptr &&
            self->input_activation_enabled_)
        {
            const bool focused = LOWORD(wparam) != WA_INACTIVE;
            if (self->password_prompt_target_ != PasswordPromptTarget::none &&
                self->password_prompt_focused_ != focused)
            {
                self->password_prompt_focused_ = focused;
                self->update_state();
            }
            if (self->active_component_view_ || self->TextSearchPanel().Visibility() == Visibility::Visible) self->update_state();
        }
        if (message == WM_GETMINMAXINFO)
        {
            auto* limits = reinterpret_cast<MINMAXINFO*>(lparam);
            const UINT dpi = GetDpiForWindow(window);
            limits->ptMinTrackSize.x = MulDiv(480, static_cast<int>(dpi), 96);
            limits->ptMinTrackSize.y = MulDiv(320, static_cast<int>(dpi), 96);
            return 0;
        }
        if (message == WM_ENTERSIZEMOVE && self != nullptr)
        {
            self->tracking_move_size_ = GetWindowRect(window, &self->move_size_start_bounds_) != FALSE;
        }
        if (message == WM_EXITSIZEMOVE && self != nullptr)
        {
            RECT bounds{};
            if (self->tracking_move_size_ && GetWindowRect(window, &bounds))
            {
                self->user_sized_ = self->user_sized_ ||
                    bounds.right - bounds.left !=
                        self->move_size_start_bounds_.right - self->move_size_start_bounds_.left ||
                    bounds.bottom - bounds.top !=
                        self->move_size_start_bounds_.bottom - self->move_size_start_bounds_.top;
            }
            self->tracking_move_size_ = false;
            self->save_current_window_placement();
        }
        if (message == WM_SYSCOMMAND && self != nullptr &&
            (wparam & 0xFFF0U) == SC_MAXIMIZE)
        {
            self->user_sized_ = true;
        }
        if (message == WM_WINDOWPOSCHANGED && self != nullptr)
        {
            self->update_text_editor_bounds();
            self->update_native_preview_bounds();
        }
        if (message == WM_DESTROY && self != nullptr)
        {
            self->acrylic_backdrop_.reset();
        }
        if (message == WM_NCDESTROY && self != nullptr)
        {
            self->update_preview_navigation_hook(false);
            glance::contracts::log_event(L"MainWindow received WM_NCDESTROY.");
            self->text_editor_.reset();
            self->release_native_preview_surface();
            self->release_web_view_control();
            RemoveWindowSubclass(window, window_subclass, 1);
            self->stop_detached_focus_monitor();
            if (self->fullscreen_chrome_timer_ != nullptr)
            {
                self->fullscreen_chrome_timer_.Stop();
            }
            if (self->media_timer_ != nullptr)
            {
                self->media_timer_.Stop();
            }
            self->state_ = glance::contracts::PreviewWindowState::closed;
            if (self->state_callback_)
            {
                self->state_callback_(self->instance_id_, self->state_);
            }
        }
        return DefSubclassProc(window, message, wparam, lparam);
    }

    void MainWindow::ShowPreview(
        std::vector<glance::app::PreviewFile> files,
        std::uint32_t focused_index,
        std::uint32_t source_kind,
        HWND source_window,
        std::wstring source_id,
        std::uint64_t source_capabilities,
        bool preserve_window)
    {
        const bool new_session = !visible_;
        // External result lists may republish focus while retaining the same file.
        // Preserve playback, zoom, and in-flight preparation across those updates.
        if (!new_session &&
            source_kind == static_cast<std::uint32_t>(glance::contracts::HostKind::external_source) &&
            source_kind_ == source_kind && source_window_ == source_window &&
            !source_id.empty() && source_id_ == source_id &&
            files.size() == 1 && current_index_ < files_.size() &&
            (glance::app::same_filesystem_preview(files_[current_index_], files.front()) ||
             (text_monitor_enabled_ && text_reader_monitored_ &&
              current_kind_ == glance::app::PreviewKind::text && files.front().is_filesystem &&
              (files.front().attributes & FILE_ATTRIBUTE_DIRECTORY) == 0 &&
              files_[current_index_].path == files.front().path)))
        {
            source_capabilities_ = source_capabilities;
            GalleryModeButton().Visibility(
                gallery_source_available() &&
                        gallery_media_kind_ != glance::contracts::components::GalleryMediaKind::none
                    ? Visibility::Visible : Visibility::Collapsed);
            return;
        }
        const bool replace_deferred_session = defer_auto_fit_show_;
        ErrorText().Text(L"");
        ErrorText().Visibility(Visibility::Collapsed);
        cli_explicit_geometry_ = preserve_window;
        if (preserve_window) placement_restore_generation_ = 0;
        if (cli_close_timer_) cli_close_timer_.Stop();
        leave_gallery(false);
        stop_detached_focus_monitor();
        preview_navigation_.clear();
        preview_forward_navigation_.clear();
        pending_folder_selection_path_.clear();
        pending_folder_scroll_offset_valid_ = false;
        files_ = std::move(files);
        file_list_collapsed_ = false;
        source_kind_ = source_kind;
        source_window_ = source_window;
        source_id_ = std::move(source_id);
        source_capabilities_ = source_capabilities;
        current_index_ = files_.empty() ? 0 : std::min<std::uint32_t>(focused_index, static_cast<std::uint32_t>(files_.size() - 1));
        if (new_session)
        {
            topmost_ = false;
            pinned_ = false;
            detached_ = false;
            user_sized_ = false;
            TopmostButton().IsChecked(false);
            PinButton().IsChecked(false);
            update_window_action_visibility();
        }
        const auto current_kind = glance::app::resolve_preview_kind(files_[current_index_].path);
        defer_auto_fit_show_ = (new_session || replace_deferred_session) &&
            should_defer_auto_fit_show(current_kind);
        visible_ = true;

        ++file_list_generation_;
        FileList().Items().Clear();
        for (std::uint32_t index = 0; index < files_.size(); ++index)
        {
            FileList().Items().Append(box_value(index));
        }
        if (files_.size() > 1)
        {
            FileList().SelectedIndex(static_cast<int>(current_index_));
        }
        update_preview_navigation_ui();

        const bool position_window = !preserve_window && !topmost_ && (new_session || !user_sized_);
        text_monitor_enabled_ = false;
        text_refresh_requested_ = false;
        ++text_monitor_epoch_;
        TextMonitorButton().IsChecked(false);
        present_file(current_index_, current_kind);
        if (position_window)
        {
            const bool awaiting_provider = !auto_fit_paused_for_multiple_files() &&
                (current_kind_ == glance::app::PreviewKind::component ||
                 (current_kind_ == glance::app::PreviewKind::generic &&
                  !files_[current_index_].is_cloud_placeholder && !files_[current_index_].path.empty()));
            placement_restore_generation_ = awaiting_provider ? content_generation_ : 0;
            const bool awaiting_size = awaiting_provider || auto_fit_applies();
            if (new_session || !awaiting_size)
                position_initial_window(awaiting_size);
        }
        update_state();
    }

    bool MainWindow::IsPreviewingFile(const std::wstring& path) const noexcept
    {
        return visible_ &&
            current_index_ < files_.size() &&
            CompareStringOrdinal(
                files_[current_index_].path.c_str(),
                -1,
                path.c_str(),
                -1,
                TRUE) == CSTR_EQUAL;
    }

    void MainWindow::CloseForReplacement()
    {
        if (cli_close_timer_) cli_close_timer_.Stop();
        stop_detached_focus_monitor();
        clear_preview_content();
        Close();
    }

    void MainWindow::HidePreview()
    {
        if (cli_close_timer_) cli_close_timer_.Stop();
        if (!visible_ || detached_)
        {
            return;
        }
        visible_ = false;
        defer_auto_fit_show_ = false;
        if (text_editor_ != nullptr) text_editor_->set_visible(false);
        ShowWindow(window_, SW_HIDE);
        set_fullscreen(false);
        clear_preview_content();
        reset_hidden_window_size();
        state_ = glance::contracts::PreviewWindowState::hidden;
        if (state_callback_)
        {
            state_callback_(instance_id_, state_);
        }
    }

    bool MainWindow::activate_folder_entry(const glance::app::ArchiveEntry& folder_entry)
    {
        if (current_index_ >= files_.size())
        {
            return false;
        }
        const auto* entry = &folder_entry;
        glance::app::PreviewFile child;
        child.display_name = entry->name;
        child.path = entry->path;
        child.parsing_name = entry->path;
        child.size = entry->original_size_known ? entry->original_size : 0;
        child.creation_time = entry->creation_time;
        child.last_write_time = entry->modified_time;
        child.attributes = entry->attributes;
        child.is_filesystem = true;
        child.is_cloud_placeholder =
            (entry->attributes &
                (FILE_ATTRIBUTE_OFFLINE |
                 FILE_ATTRIBUTE_RECALL_ON_DATA_ACCESS |
                 FILE_ATTRIBUTE_RECALL_ON_OPEN)) != 0;

        preview_navigation_.push_back(capture_preview_navigation());
        preview_forward_navigation_.clear();
        files_[current_index_] = std::move(child);
        pending_folder_selection_path_.clear();
        pending_folder_scroll_offset_valid_ = false;
        update_preview_navigation_ui();
        present_file(current_index_);
        return true;
    }

    bool MainWindow::NavigateBack()
    {
        return navigate_preview_history(false);
    }

    MainWindow::PreviewNavigationEntry MainWindow::capture_preview_navigation()
    {
        PreviewNavigationEntry entry;
        entry.file = files_[current_index_];
        entry.selected_path = pending_folder_selection_path_;
        if (const auto* selected = selected_folder_entry()) entry.selected_path = selected->path;
        entry.window_bounds_valid = GetWindowRect(window_, &entry.window_bounds) != FALSE;
        entry.folder_scroll_offset = pending_folder_scroll_offset_;
        entry.folder_scroll_offset_valid = pending_folder_scroll_offset_valid_;
        if (archive_preview_is_directory_ && !pending_folder_scroll_offset_valid_)
        {
            if (const auto scroller = find_scroll_viewer(FolderEntryList()))
            {
                entry.folder_scroll_offset = scroller.VerticalOffset();
                entry.folder_scroll_offset_valid = true;
            }
        }
        return entry;
    }

    bool MainWindow::can_navigate_preview_history(bool forward) const noexcept
    {
        return visible_ && !xaml_modal_overlay_active_ && password_prompt_target_ == PasswordPromptTarget::none &&
            current_index_ < files_.size() &&
            !(forward ? preview_forward_navigation_ : preview_navigation_).empty();
    }

    void MainWindow::update_preview_navigation_hook(bool active)
    {
        std::erase(preview_navigation_windows_, this);
        if (active) preview_navigation_windows_.push_back(this);
        if (!preview_navigation_windows_.empty() && !preview_navigation_hook_)
        {
            preview_navigation_hook_ = SetWindowsHookExW(
                WH_MOUSE_LL, preview_navigation_mouse_hook, GetModuleHandleW(nullptr), 0);
        }
        else if (preview_navigation_windows_.empty() && preview_navigation_hook_)
        {
            UnhookWindowsHookEx(std::exchange(preview_navigation_hook_, nullptr));
        }
    }

    void MainWindow::update_preview_mouse_bounds() noexcept
    {
        preview_mouse_bounds_valid_ = false;
        try
        {
            const auto root = RootGrid();
            if (!root.XamlRoot()) return;
            const double scale = root.XamlRoot().RasterizationScale();
            const auto bounds = [&](FrameworkElement const& element) {
                const auto origin = element.TransformToVisual(root).TransformPoint({ 0, 0 });
                return RECT{
                    static_cast<LONG>(std::floor(origin.X * scale)),
                    static_cast<LONG>(std::floor(origin.Y * scale)),
                    static_cast<LONG>(std::ceil((origin.X + element.ActualWidth()) * scale)),
                    static_cast<LONG>(std::ceil((origin.Y + element.ActualHeight()) * scale)) };
            };
            preview_mouse_content_bounds_ = bounds(PreviewContentHost());
            preview_mouse_title_bounds_ = bounds(PreviewTitleBar());
            preview_mouse_footer_bounds_ = bounds(PreviewFooterBar());
            preview_mouse_control_bounds_.clear();
            for (FrameworkElement const& element : {GalleryPreviousButton().as<FrameworkElement>(),
                GalleryNextButton().as<FrameworkElement>(), GalleryProgressPanel().as<FrameworkElement>()})
                if (element.Visibility() == Visibility::Visible) preview_mouse_control_bounds_.push_back(bounds(element));
            preview_mouse_bounds_valid_ = true;
        }
        catch (...) {}
    }

    bool MainWindow::is_preview_content_point(POINT point) const noexcept
    {
        return preview_mouse_bounds_valid_ && ScreenToClient(window_, &point) &&
            PtInRect(&preview_mouse_content_bounds_, point) &&
            std::none_of(preview_mouse_control_bounds_.begin(), preview_mouse_control_bounds_.end(),
                [&](const RECT& bounds) { return PtInRect(&bounds, point); }) &&
            !((!fullscreen_ || fullscreen_title_visible_) && PtInRect(&preview_mouse_title_bounds_, point)) &&
            !((!fullscreen_ || fullscreen_footer_visible_) && PtInRect(&preview_mouse_footer_bounds_, point));
    }

    bool MainWindow::can_handle_preview_mouse(bool forward, bool right_click) const noexcept
    {
        if (!visible_ || xaml_modal_overlay_active_ || password_prompt_target_ != PasswordPromptTarget::none ||
            current_index_ >= files_.size() || (right_click && exclude_right_click_navigation_)) return false;
        return can_navigate_preview_history(forward) || (right_click && right_click_close_enabled_);
    }

    LRESULT CALLBACK MainWindow::preview_navigation_mouse_hook(int code, WPARAM message, LPARAM data) noexcept
    {
        if (code == HC_ACTION && (message == WM_RBUTTONDOWN || message == WM_RBUTTONUP ||
            message == WM_XBUTTONDOWN || message == WM_XBUTTONUP))
        {
            const auto& input = *reinterpret_cast<const MSLLHOOKSTRUCT*>(data);
            const bool right_click = message == WM_RBUTTONDOWN || message == WM_RBUTTONUP;
            const bool forward = (message == WM_XBUTTONDOWN || message == WM_XBUTTONUP) &&
                HIWORD(input.mouseData) == XBUTTON2;
            const HWND target = GetAncestor(WindowFromPoint(input.pt), GA_ROOT);
            for (auto* window : preview_navigation_windows_)
            {
                if (!window->can_handle_preview_mouse(forward, right_click) ||
                    !window->is_preview_content_point(input.pt)) continue;
                for (HWND owner = target; owner; owner = GetWindow(owner, GW_OWNER))
                {
                    if (owner != window->window_) continue;
                    try
                    {
                        if (message == WM_RBUTTONDOWN || message == WM_XBUTTONDOWN ||
                            window->queue_preview_history_navigation(forward, right_click))
                            return 1;
                    }
                    catch (...) {}
                    break;
                }
            }
        }
        return CallNextHookEx(preview_navigation_hook_, code, message, data);
    }

    bool MainWindow::queue_preview_history_navigation(bool forward, bool right_click)
    {
        if (!can_handle_preview_mouse(forward, right_click)) return false;
        return DispatcherQueue().TryEnqueue([weak = get_weak(), generation = content_generation_, forward, right_click] {
            if (const auto self = weak.get(); self && self->content_generation_ == generation &&
                self->can_handle_preview_mouse(forward, right_click))
            {
                try
                {
                    if (!self->navigate_preview_history(forward) && right_click && self->right_click_close_enabled_)
                        self->ClosePreviewButton_Click(nullptr, nullptr);
                }
                catch (...) { glance::contracts::log_event(L"Preview history navigation failed."); }
            }
        });
    }

    bool MainWindow::navigate_preview_history(bool forward)
    {
        auto& source = forward ? preview_forward_navigation_ : preview_navigation_;
        auto& destination = forward ? preview_navigation_ : preview_forward_navigation_;
        if (source.empty() || current_index_ >= files_.size())
        {
            return false;
        }

        if (fullscreen_) set_fullscreen(false);
        leave_gallery(false);
        destination.push_back(capture_preview_navigation());
        auto parent = std::move(source.back());
        source.pop_back();
        files_[current_index_] = std::move(parent.file);
        pending_folder_selection_path_ = std::move(parent.selected_path);
        pending_folder_scroll_offset_ = parent.folder_scroll_offset;
        pending_folder_scroll_offset_valid_ = parent.folder_scroll_offset_valid;
        update_preview_navigation_ui();
        present_file(current_index_);
        if (parent.window_bounds_valid)
        {
            SetWindowPos(
                window_,
                nullptr,
                parent.window_bounds.left,
                parent.window_bounds.top,
                parent.window_bounds.right - parent.window_bounds.left,
                parent.window_bounds.bottom - parent.window_bounds.top,
                SWP_NOACTIVATE | SWP_NOZORDER);
        }
        return true;
    }

    void MainWindow::update_preview_navigation_ui()
    {
        update_preview_navigation_hook(visible_ &&
            (right_click_close_enabled_ || !preview_navigation_.empty() || !preview_forward_navigation_.empty()));
        BackButton().Visibility(
            preview_navigation_.empty() ? Visibility::Collapsed : Visibility::Visible);
        const bool show_file_list = preview_navigation_.empty() && files_.size() > 1;
        const bool collapsed = file_list_collapsed_;
        const auto maximum = PreviewContentHost().ActualWidth() > 0
            ? std::clamp(PreviewContentHost().ActualWidth() - 280.0, 160.0, 480.0) : 480.0;
        FileListColumn().Width(GridLength{
            show_file_list ? (collapsed ? 36.0 : std::min<double>(file_list_preferences_.width, maximum)) : 0.0,
            GridUnitType::Pixel });
        FileListPanel().Visibility(show_file_list ? Visibility::Visible : Visibility::Collapsed);
        FileListPanel().Padding(Thickness{0.0, 0.0, collapsed ? 0.0 : 12.0, 0.0});
        FileList().Visibility(collapsed ? Visibility::Collapsed : Visibility::Visible);
        FileListCountText().Visibility(collapsed ? Visibility::Collapsed : Visibility::Visible);
        FileListResizeHandle().Visibility(show_file_list && !collapsed ? Visibility::Visible : Visibility::Collapsed);
        FileListToggleIcon().Glyph(collapsed ? L"\xE76C" : L"\xE76B");
        ToolTipService::SetToolTip(FileListToggleButton(), box_value(glance::app::localize(
            collapsed ? L"FileListExpand" : L"FileListCollapse")));
        FileListCountText().Text(glance::app::localize_format(L"ItemCount", {std::to_wstring(files_.size())}));
    }

    const glance::app::ArchiveEntry* MainWindow::selected_folder_entry() noexcept
    {
        if (!archive_preview_is_directory_ || archive_render_state_ == nullptr) return nullptr;
        const int index = FolderEntryList().SelectedIndex();
        if (index < 0 || static_cast<std::size_t>(index) >= archive_render_state_->preview.entries.size())
            return nullptr;
        return &archive_render_state_->preview.entries[static_cast<std::size_t>(index)];
    }

    void MainWindow::release_component_view()
    {
        ComponentViewPresenter().Content(nullptr);
        ComponentViewPresenter().Visibility(Visibility::Collapsed);
        active_component_view_.reset();
        component_input_active_ = false;
        update_input_activation();
        component_view_registration_.reset();
        component_view_session_ = 0;
        component_view_failed_ = false;
    }

    void MainWindow::clear_preview_content()
    {
        close_text_search();
        window_placement_identity_ = {};
        release_component_view();
        text_monitor_enabled_ = false;
        text_refresh_requested_ = false;
        ++text_monitor_epoch_;
        TextMonitorButton().IsChecked(false);
        stop_text_monitor();
        leave_gallery(false);
        release_native_preview_surface();
        if (shell_file_cancellation_)
        {
            shell_file_cancellation_->store(true, std::memory_order_release);
            shell_file_cancellation_.reset();
        }
        if (image_load_operation_ != nullptr)
        {
            try
            {
                image_load_operation_.Cancel();
            }
            catch (...)
            {
            }
            image_load_operation_ = nullptr;
        }
        defer_auto_fit_show_ = false;
        cancel_pdf_render();
        cancel_format_identification();
        if (component_preparation_cancellation_)
        {
            component_preparation_cancellation_->store(true);
            component_preparation_cancellation_.reset();
        }
        cancel_archive_icon_load();
        glance::app::cancel_text_preview_read(current_text_reader_);
        reset_json_preview();
        reset_csv_preview();
        clear_web_view_content();
        active_component_web_preview_.reset();
        exclude_right_click_navigation_ = false;
        active_component_file_directory_.reset();
        active_file_directory_descriptor_ = {};
        active_file_directory_columns_.clear();
        active_component_preview_.reset();
        active_component_refinement_.reset();
        component_refinement_text_.clear();
        component_refinement_started_ = false;
        component_loading_language_.clear();
        ++content_generation_;
        stop_media_playback();

        ImagePreview().Source(nullptr);
        ImageMetadataText().Blocks().Clear();
        ImageMetadataOverlay().Visibility(Visibility::Collapsed);
        reset_component_hover_info();
        component_hover_info_text_.clear();
        component_hover_cache_component_id_.clear();
        component_hover_cache_info_id_.clear();
        MediaCoverImage().Source(nullptr);
        MediaTitleText().Text(L"");
        MediaAlbumText().Text(L"");
        MediaArtistText().Text(L"");
        MediaTimeText().Text(L"0:00 / 0:00");
        PdfPageImage().Source(nullptr);
        PdfLoadingOverlay().Visibility(Visibility::Collapsed);
        PdfPageText().Text(L"");
        PdfThumbnailList().Items().Clear();
        PdfOutlineTree().RootNodes().Clear();
        hide_password_prompt();
        if (text_editor_ != nullptr)
        {
            text_editor_->clear();
            text_editor_->set_visible(false);
        }
        set_text_loading(false);
        TextEncodingText().Text(L"");
        dismiss_preview_info_bar();
        if (font_size_overlay_timer_ != nullptr)
        {
            font_size_overlay_timer_.Stop();
        }
        TextFontSizeOverlay().Visibility(Visibility::Collapsed);
        TextSelectionCopyButton().Visibility(Visibility::Collapsed);
        archive_render_state_.reset();
        archive_preview_is_directory_ = false;
        archive_entry_compressed_size_available_ = false;
        update_archive_header_state();
        ArchiveEntryTree().RootNodes().Clear();
        FolderEntryList().Items().Clear();
        ArchiveStatusText().Text(L"");
        preview_navigation_.clear();
        preview_forward_navigation_.clear();
        pending_folder_selection_path_.clear();
        pending_folder_scroll_offset_valid_ = false;
        BackButton().Visibility(Visibility::Collapsed);
        update_preview_navigation_hook(false);
        ++file_list_generation_;
        FileList().Items().Clear();
        FileListPanel().Visibility(Visibility::Collapsed);
        FileListResizeHandle().Visibility(Visibility::Collapsed);
        FileListResizeHandle().ReleasePointerCaptures();
        FileListColumn().Width(GridLength{ 0, GridUnitType::Pixel });

        TitleText().Text(L"");
        FooterMetadataText().Text(L"");
        FileNameText().Text(L"");
        FilePathText().Text(L"");
        FileMetadataText().Text(L"");
        GenericFileIconImage().Source(nullptr);
        GenericFileIconImage().Visibility(Visibility::Collapsed);
        GenericFileFallbackIcon().Visibility(Visibility::Visible);
        GenericPropertiesRows().Children().Clear();
        GenericPropertiesRows().RowDefinitions().Clear();
        generic_file_information_.clear();
        generic_file_header_.clear();
        generic_file_header_size_ = 0;
        generic_file_information_ready_ = false;
        generic_file_information_loading_ = false;
        GenericAdvancedInfoPanel().Visibility(Visibility::Collapsed);
        LoadCloudFileButton().Visibility(Visibility::Collapsed);
        GenericAdvancedInfoButton().Visibility(Visibility::Collapsed);
        ComponentStatusControls().Children().Clear();
        PreviewModeButton().Visibility(Visibility::Collapsed);
        PreviewModeButton().IsChecked(false);
        ErrorText().Text(L"");
        ErrorText().Visibility(Visibility::Collapsed);
        ComponentLoadingText().Text(L"");
        ComponentLoadingText().Visibility(Visibility::Collapsed);
        GenericPanel().Visibility(Visibility::Visible);
        TextPanel().Visibility(Visibility::Collapsed);
        ImagePanel().Visibility(Visibility::Collapsed);
        MediaPanel().Visibility(Visibility::Collapsed);
        PdfPanel().Visibility(Visibility::Collapsed);
        NativeDocumentPanel().Visibility(Visibility::Collapsed);
        ArchivePanel().Visibility(Visibility::Collapsed);
        TextStatusControls().Visibility(Visibility::Collapsed);
        TextFindButton().Visibility(Visibility::Collapsed);
        ImageStatusControls().Visibility(Visibility::Collapsed);
        SyntaxHighlightButton().Visibility(Visibility::Collapsed);
        TextMonitorButton().Visibility(Visibility::Collapsed);
        WordWrapButton().Visibility(Visibility::Collapsed);
        LineNumbersButton().Visibility(Visibility::Collapsed);

        current_text_.clear();
        text_line_endings_.clear();
        text_source_bytes_read_ = 0;
        current_text_path_.clear();
        current_text_markdown_ = false;
        current_text_web_ = false;
        web_preview_available_ = false;
        current_text_reader_.reset();
        current_text_has_more_ = false;
        text_chunk_loading_ = false;
        image_metadata_.clear();
        image_metadata_json_.clear();
        image_taken_time_.clear();
        image_capture_parameters_.clear();
        image_color_info_.clear();
        image_capture_device_.clear();
        media_dimensions_.clear();
        media_color_info_.clear();
        media_playback_info_.clear();
        media_playback_item_ = nullptr;
        media_playback_generation_ = 0;
        footer_access_mode_.clear();
        footer_access_loaded_ = false;
        footer_access_requested_ = false;
        files_.clear();
        current_index_ = 0;
        source_kind_ = 0;
        source_window_ = nullptr;
        foreground_when_unpinned_ = nullptr;
        current_kind_ = glance::app::PreviewKind::generic;
        content_preview_kind_ = glance::app::PreviewKind::generic;
        basic_info_mode_ = false;
        media_is_audio_ = false;
        image_metadata_visible_ = false;
        image_panning_ = false;
        image_pixel_width_ = 0;
        image_pixel_height_ = 0;
        image_bits_per_pixel_ = 0;
        pdf_panning_ = false;
        pdf_page_index_ = 0;
        pdf_page_count_ = 0;
        pdf_thumbnail_items_built_ = 0;
        pdf_source_path_.clear();
        pdf_password_.clear();
        pdf_outline_.clear();
        pdf_wheel_delta_ = 0;
        release_large_preview_buffers();
    }

    void MainWindow::release_large_preview_buffers()
    {
        const auto release_string = [](std::wstring& value) {
            if (value.capacity() > retained_preview_buffer_limit_bytes / sizeof(wchar_t))
            {
                std::wstring{}.swap(value);
            }
        };
        const auto release_vector = []<typename T>(std::vector<T>& value) {
            if (value.capacity() > retained_preview_buffer_limit_bytes / sizeof(T))
            {
                std::vector<T>{}.swap(value);
            }
        };

        release_string(current_text_);
        release_vector(files_);
        release_vector(pdf_outline_);
    }

    void MainWindow::cancel_pdf_render() noexcept
    {
        if (pdf_page_render_cancellation_) pdf_page_render_cancellation_->store(true);
        for (const auto& [page, cancellation] : pdf_thumbnail_cancellations_)
        {
            cancellation->store(true);
        }
        pdf_thumbnail_cancellations_.clear();
        if (pdf_render_client_ != nullptr)
        {
            const auto generation = pdf_render_client_->cancel_document();
            close_pdf_document_async(pdf_render_client_, generation);
        }
    }

    fire_and_forget MainWindow::close_pdf_document_async(
        std::shared_ptr<glance::app::PagedDocumentRenderClient> session,
        std::uint64_t generation)
    {
        try
        {
            co_await resume_background();
            session->close_document(generation);
        }
        catch (...)
        {
        }
    }

    void MainWindow::reset_hidden_window_size() noexcept
    {
        if (window_ == nullptr)
        {
            return;
        }
        const UINT dpi = GetDpiForWindow(window_);
        const auto preferences = glance::app::load_window_preferences();
        SetWindowPos(
            window_,
            nullptr,
            0,
            0,
            MulDiv(static_cast<int>(preferences.default_width), static_cast<int>(dpi), 96),
            MulDiv(static_cast<int>(preferences.default_height), static_cast<int>(dpi), 96),
            SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
    }

    void MainWindow::position_initial_window(bool preserve_current_size)
    {
        if (fullscreen_)
        {
            reveal_deferred_preview();
            return;
        }
        const auto preferences = glance::app::load_window_preferences();
        const auto memory = glance::app::load_window_placement(current_window_placement_identity());
        const HWND reference_window = source_window_ != nullptr
            ? source_window_
            : GetForegroundWindow();
        HMONITOR monitor = MonitorFromWindow(reference_window, MONITOR_DEFAULTTONEAREST);
        MONITORINFO info{ sizeof(MONITORINFO) };
        GetMonitorInfoW(monitor, &info);

        const UINT dpi = reference_window != nullptr ? GetDpiForWindow(reference_window) : 96;
        const POINT saved_center_offset = preferences.remember_position
            ? memory.center_offset.value_or(POINT{})
            : POINT{};
        const POINT center_offset{
            MulDiv(saved_center_offset.x, static_cast<int>(dpi), 96),
            MulDiv(saved_center_offset.y, static_cast<int>(dpi), 96) };
        int desired_width = MulDiv(static_cast<int>(preferences.default_width), static_cast<int>(dpi), 96);
        int desired_height = MulDiv(static_cast<int>(preferences.default_height), static_cast<int>(dpi), 96);
        if (preserve_current_size)
        {
            RECT bounds{};
            if (GetWindowRect(window_, &bounds))
            {
                desired_width = bounds.right - bounds.left;
                desired_height = bounds.bottom - bounds.top;
            }
        }
        else if (preferences.remember_size && !auto_fit_applies())
        {
            if (const auto& saved_size = memory.size)
            {
                desired_width = MulDiv(saved_size->cx, static_cast<int>(dpi), 96);
                desired_height = MulDiv(saved_size->cy, static_cast<int>(dpi), 96);
            }
        }
        const int work_width = info.rcWork.right - info.rcWork.left;
        const int work_height = info.rcWork.bottom - info.rcWork.top;
        const int minimum_width = MulDiv(480, static_cast<int>(dpi), 96);
        const int minimum_height = MulDiv(320, static_cast<int>(dpi), 96);
        const int width = std::clamp(desired_width, std::min(minimum_width, work_width), work_width);
        const int height = std::clamp(desired_height, std::min(minimum_height, work_height), work_height);
        const auto position = window_position_for_center_offset(
            info.rcMonitor,
            info.rcWork,
            width,
            height,
            center_offset);

        SetWindowPos(
            window_,
            HWND_TOPMOST,
            position.x,
            position.y,
            width,
            height,
            SWP_NOACTIVATE);
        if (!topmost_)
        {
            SetWindowPos(
                window_,
                HWND_NOTOPMOST,
                0,
                0,
                0,
                0,
                SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        }
        if (!defer_auto_fit_show_ && !IsWindowVisible(window_))
        {
            show_prepared_window();
        }
    }

    bool MainWindow::should_defer_auto_fit_show(glance::app::PreviewKind kind) const noexcept
    {
        if (current_index_ >= files_.size())
        {
            return false;
        }
        const auto& file = files_[current_index_];
        if (file.path.empty() || file.is_cloud_placeholder ||
            (file.attributes & FILE_ATTRIBUTE_DIRECTORY) != 0)
        {
            return false;
        }

        if (kind == glance::app::PreviewKind::text)
        {
            return true;
        }

        const auto preferences = glance::app::load_window_preferences();
        if (!preferences.auto_fit_media || !preferences.show_after_auto_fit || auto_fit_paused_for_multiple_files() ||
            glance::app::auto_fit_ignores_path(preferences, file.path))
        {
            return false;
        }

        return kind == glance::app::PreviewKind::component ||
            kind == glance::app::PreviewKind::image ||
            kind == glance::app::PreviewKind::document ||
            (kind == glance::app::PreviewKind::media &&
             glance::app::gallery_media_kind(file.path) !=
                 glance::contracts::components::GalleryMediaKind::audio);
    }

    void MainWindow::show_prepared_window() noexcept
    {
        if (window_ == nullptr)
        {
            return;
        }

        BOOL cloaked = TRUE;
        const bool cloak_applied = SUCCEEDED(
            DwmSetWindowAttribute(window_, DWMWA_CLOAK, &cloaked, sizeof(cloaked)));
        update_native_preview_visibility();
        ShowWindow(window_, SW_SHOWNOACTIVATE);
        UpdateWindow(window_);
        update_text_editor_bounds();
        update_text_editor_visibility();
        if (cloak_applied)
        {
            const auto weak = get_weak();
            const bool queued = DispatcherQueue().TryEnqueue(
                Microsoft::UI::Dispatching::DispatcherQueuePriority::Low,
                [weak] {
                    if (const auto self = weak.get(); self && self->visible_)
                    {
                        static_cast<void>(DwmFlush());
                        const BOOL uncloaked = FALSE;
                        static_cast<void>(DwmSetWindowAttribute(
                            self->window_, DWMWA_CLOAK, &uncloaked, sizeof(uncloaked)));
                        self->update_native_preview_visibility();
                    }
                });
            if (!queued)
            {
                cloaked = FALSE;
                static_cast<void>(
                    DwmSetWindowAttribute(window_, DWMWA_CLOAK, &cloaked, sizeof(cloaked)));
                update_native_preview_visibility();
            }
        }
        else
        {
            update_native_preview_visibility();
        }
    }

    void MainWindow::reveal_deferred_preview() noexcept
    {
        if (!defer_auto_fit_show_ || window_ == nullptr)
        {
            return;
        }
        if (current_kind_ == glance::app::PreviewKind::text && text_loading_)
        {
            return;
        }
        defer_auto_fit_show_ = false;
        show_prepared_window();
    }

    bool MainWindow::auto_fit_paused_for_multiple_files() const noexcept
    {
        return files_.size() > 1 && glance::app::load_window_preferences().pause_auto_fit_for_multiple_files;
    }

    glance::app::WindowPlacementIdentity MainWindow::current_window_placement_identity() const
    {
        return auto_fit_paused_for_multiple_files()
            ? glance::app::WindowPlacementIdentity{L"MultipleFiles"}
            : window_placement_identity_;
    }

    bool MainWindow::auto_fit_applies(bool dynamic_update) const noexcept
    {
        const auto preferences = glance::app::load_window_preferences();
        if (fullscreen_ || (topmost_ && preferences.pause_auto_fit_when_topmost) || user_sized_ || !preferences.auto_fit_media ||
            (preferences.pause_auto_fit_in_gallery && gallery_mode_ != GalleryMode::inactive) ||
            auto_fit_paused_for_multiple_files() ||
            (dynamic_update && !preferences.dynamic_auto_fit) ||
            (current_index_ < files_.size() &&
                glance::app::auto_fit_ignores_path(preferences, files_[current_index_].path)))
        {
            return false;
        }
        return current_kind_ == glance::app::PreviewKind::image ||
            current_kind_ == glance::app::PreviewKind::document ||
            (current_kind_ == glance::app::PreviewKind::native_document && native_preview_has_content_size_) ||
            (current_kind_ == glance::app::PreviewKind::media && !media_is_audio_);
    }

    void MainWindow::auto_fit_window_to_content(
        double content_width,
        double content_height,
        bool dynamic_update) noexcept
    {
        if (cli_explicit_geometry_) { reveal_deferred_preview(); return; }
        if (window_ == nullptr)
        {
            return;
        }
        if (!auto_fit_applies(dynamic_update) ||
            content_width <= 0.0 || content_height <= 0.0)
        {
            reveal_deferred_preview();
            return;
        }

        RECT bounds{};
        if (!GetWindowRect(window_, &bounds))
        {
            reveal_deferred_preview();
            return;
        }
        HMONITOR monitor = MonitorFromWindow(window_, MONITOR_DEFAULTTONEAREST);
        MONITORINFO info{ sizeof(MONITORINFO) };
        if (!GetMonitorInfoW(monitor, &info))
        {
            reveal_deferred_preview();
            return;
        }

        FrameworkElement panel = current_kind_ == glance::app::PreviewKind::image
            ? ImagePanel().as<FrameworkElement>()
            : current_kind_ == glance::app::PreviewKind::media
                ? MediaPanel().as<FrameworkElement>()
                : current_kind_ == glance::app::PreviewKind::native_document
                    ? (active_component_view_ ? ComponentViewPresenter().as<FrameworkElement>()
                                              : NativeDocumentPanel().as<FrameworkElement>())
                    : PdfPanel().as<FrameworkElement>();
        const double layout_scale = GetDpiForWindow(window_) / 96.0;
        const int current_width = bounds.right - bounds.left;
        const int current_height = bounds.bottom - bounds.top;
        int horizontal_chrome = std::max(
            0,
            current_width - static_cast<int>(std::lround(panel.ActualWidth() * layout_scale)));
        if (current_kind_ == glance::app::PreviewKind::document)
        {
            horizontal_chrome += static_cast<int>(std::lround(PdfNavigationColumn().ActualWidth() * layout_scale));
        }
        const int vertical_chrome = std::max(0, current_height - static_cast<int>(std::lround(panel.ActualHeight() * layout_scale)));
        const int work_width = info.rcWork.right - info.rcWork.left;
        const int work_height = info.rcWork.bottom - info.rcWork.top;
        const auto preferences = glance::app::load_window_preferences();
        const double maximum_fraction = preferences.adaptive_maximum_percent / 100.0;
        const double minimum_fraction = preferences.adaptive_minimum_percent / 100.0;
        const int maximum_width = std::max(
            1,
            static_cast<int>(std::floor(work_width * maximum_fraction)));
        const int maximum_height = std::max(
            1,
            static_cast<int>(std::floor(work_height * maximum_fraction)));
        const int adaptive_minimum_width = std::max(
            1,
            static_cast<int>(std::ceil(work_width * minimum_fraction)));
        const int adaptive_minimum_height = std::max(
            1,
            static_cast<int>(std::ceil(work_height * minimum_fraction)));
        const UINT dpi = GetDpiForWindow(window_);
        const int minimum_width = std::min(maximum_width, MulDiv(480, static_cast<int>(dpi), 96));
        const int minimum_height = std::min(maximum_height, MulDiv(320, static_cast<int>(dpi), 96));

        const double maximum_content_width = std::max(1, maximum_width - horizontal_chrome);
        const double maximum_content_height = std::max(1, maximum_height - vertical_chrome);
        const double minimum_content_width = std::max(1, minimum_width - horizontal_chrome);
        const double minimum_content_height = std::max(1, minimum_height - vertical_chrome);
        const double interface_lower_scale = std::max(
            minimum_content_width / content_width,
            minimum_content_height / content_height);
        const double adaptive_lower_scale = std::min(
            std::max(0, adaptive_minimum_width - horizontal_chrome) / content_width,
            std::max(0, adaptive_minimum_height - vertical_chrome) / content_height);
        const double lower_scale = std::max(interface_lower_scale, adaptive_lower_scale);
        const double upper_scale = std::min(
            maximum_content_width / content_width,
            maximum_content_height / content_height);
        const double scale = lower_scale > upper_scale
            ? upper_scale
            : std::clamp(1.0, lower_scale, upper_scale);
        const int width = std::clamp(
            static_cast<int>(std::lround(content_width * scale)) + horizontal_chrome,
            minimum_width,
            maximum_width);
        const int height = std::clamp(
            static_cast<int>(std::lround(content_height * scale)) + vertical_chrome,
            minimum_height,
            maximum_height);
        const auto memory = glance::app::load_window_placement(current_window_placement_identity());
        const POINT saved_center_offset = preferences.remember_position
            ? memory.center_offset.value_or(POINT{})
            : POINT{};
        const POINT center_offset{
            MulDiv(saved_center_offset.x, static_cast<int>(dpi), 96),
            MulDiv(saved_center_offset.y, static_cast<int>(dpi), 96) };
        const auto position = window_position_for_center_offset(
            info.rcMonitor,
            info.rcWork,
            width,
            height,
            center_offset);
        const bool reveal_after_resize = defer_auto_fit_show_;
        if (SetWindowPos(
            window_,
            nullptr,
            position.x,
            position.y,
            width,
            height,
            SWP_NOACTIVATE | SWP_NOZORDER))
        {
            if (reveal_after_resize)
            {
                reveal_deferred_preview();
            }
        }
        else if (reveal_after_resize)
        {
            reveal_deferred_preview();
        }
    }

    void MainWindow::save_current_window_placement() const noexcept
    {
        if (cli_explicit_geometry_) return;
        if (!visible_ || fullscreen_ || window_ == nullptr || IsZoomed(window_) || detached_ ||
            (pinned_ && topmost_))
        {
            return;
        }
        const auto preferences = glance::app::load_window_preferences();
        if (!preferences.remember_size && !preferences.remember_position)
        {
            return;
        }
        RECT bounds{};
        if (!GetWindowRect(window_, &bounds))
        {
            return;
        }
        glance::app::WindowPlacementMemory memory;
        if (preferences.remember_size && user_sized_)
        {
            const UINT dpi = GetDpiForWindow(window_);
            memory.size = SIZE{
                    MulDiv(bounds.right - bounds.left, 96, static_cast<int>(dpi)),
                    MulDiv(bounds.bottom - bounds.top, 96, static_cast<int>(dpi)) };
        }
        if (preferences.remember_position)
        {
            HMONITOR monitor = MonitorFromWindow(window_, MONITOR_DEFAULTTONEAREST);
            MONITORINFO info{ sizeof(MONITORINFO) };
            if (!GetMonitorInfoW(monitor, &info))
            {
                return;
            }
            const int window_center_x = bounds.left + (bounds.right - bounds.left) / 2;
            const int window_center_y = bounds.top + (bounds.bottom - bounds.top) / 2;
            const int monitor_center_x =
                info.rcMonitor.left + (info.rcMonitor.right - info.rcMonitor.left) / 2;
            const int monitor_center_y =
                info.rcMonitor.top + (info.rcMonitor.bottom - info.rcMonitor.top) / 2;
            const UINT dpi = GetDpiForWindow(window_);
            memory.center_offset = POINT{
                    MulDiv(window_center_x - monitor_center_x, 96, static_cast<int>(dpi)),
                    MulDiv(window_center_y - monitor_center_y, 96, static_cast<int>(dpi)) };
        }
        glance::app::save_window_placement(current_window_placement_identity(), memory);
    }

    void MainWindow::release_native_preview_surface() noexcept
    {
        ++native_preview_resize_request_;
        const bool cancel = native_media_active_ || !native_preview_ready_;
        native_preview_ready_ = false;
        native_preview_has_content_size_ = false;
        native_media_active_ = false;
        native_media_query_in_flight_ = false;
        native_media_dimensions_applied_ = false;
        native_media_state_ = {};
        active_native_media_component_id_.clear();
        auto surface = std::exchange(native_preview_surface_, nullptr);
        if (surface == nullptr)
        {
            return;
        }
        if (cancel)
        {
            surface->cancel();
        }
        surface->set_visible(false);
        surface->destroy_surface();
        shutdown_native_preview_surface_async(std::move(surface));
    }

    fire_and_forget MainWindow::shutdown_native_preview_surface_async(
        std::shared_ptr<glance::app::NativePreviewSurface> surface)
    {
        co_await resume_background();
        surface->shutdown();
    }

    fire_and_forget MainWindow::load_native_preview_async(
        std::shared_ptr<glance::app::NativePreviewSurface> surface,
        std::wstring path,
        std::uint64_t generation)
    {
        const auto weak = get_weak();
        const auto dispatcher = DispatcherQueue();
        const auto visuals = native_preview_visuals(RootGrid().ActualTheme());
        const auto dpi = GetDpiForWindow(window_);
        const auto extension = effective_extension_;
        co_await resume_background();
        const auto status = surface->open(path, visuals, dpi, glance::app::current_ui_language(), extension);
        const auto content_size = status == glance::contracts::native_preview::Status::success
            ? surface->content_size()
            : std::optional<glance::contracts::native_preview::ContentSize>{};
        static_cast<void>(dispatcher.TryEnqueue([
            weak,
            surface = std::move(surface),
            status,
            content_size,
            generation]() mutable {
            const auto lifetime = weak.get();
            if (lifetime == nullptr ||
                generation != lifetime->content_generation_ ||
                surface != lifetime->native_preview_surface_ ||
                lifetime->current_kind_ != glance::app::PreviewKind::native_document)
            {
                return;
            }
            if (status != glance::contracts::native_preview::Status::success)
            {
                glance::contracts::log_event(
                    L"Native preview host failed during " +
                    std::wstring(native_preview_status_name(status)) + L" (status " +
                    std::to_wstring(static_cast<std::uint32_t>(status)) + L").");
                lifetime->release_native_preview_surface();
                if (lifetime->current_index_ < lifetime->files_.size())
                {
                    lifetime->present_generic(lifetime->files_[lifetime->current_index_]);
                }
                return;
            }
            lifetime->native_preview_ready_ = true;
            lifetime->NativeDocumentLoadingOverlay().Visibility(Visibility::Collapsed);
            lifetime->native_preview_has_content_size_ = content_size && content_size->width > 0 && content_size->height > 0;
            if (lifetime->native_preview_has_content_size_)
            {
                const double scale = GetDpiForWindow(lifetime->window_) / 96.0;
                lifetime->auto_fit_window_to_content(content_size->width * scale, content_size->height * scale);
            }
            lifetime->update_native_preview_bounds();
            lifetime->update_native_preview_visibility();
        }));
    }

    fire_and_forget MainWindow::load_native_media_async(
        std::shared_ptr<glance::app::NativePreviewSurface> surface,
        std::wstring path,
        std::wstring component_id,
        std::uint64_t settings_generation,
        std::uint64_t generation,
        bool autoplay)
    {
        const auto weak = get_weak();
        const auto dispatcher = DispatcherQueue();
        const auto visuals = native_preview_visuals(RootGrid().ActualTheme());
        const auto dpi = GetDpiForWindow(window_);
        const auto volume = static_cast<std::uint32_t>(std::clamp(
            MediaVolumeSlider().Value(),
            0.0,
            100.0));
        co_await resume_background();
        const auto status = surface->open(path, visuals, dpi, glance::app::current_ui_language());
        if (status == glance::contracts::native_preview::Status::success)
        {
            const auto settings = glance::app::component_setting_values(component_id);
            if (!settings.empty())
            {
                static_cast<void>(surface->media_set_settings(
                    settings,
                    settings_generation));
            }
            static_cast<void>(surface->media_set_volume(volume));
            static_cast<void>(surface->media_set_muted(false));
            if (autoplay)
            {
                static_cast<void>(surface->media_play());
            }
        }
        static_cast<void>(dispatcher.TryEnqueue([
            weak,
            surface = std::move(surface),
            status,
            generation]() mutable {
            const auto lifetime = weak.get();
            if (lifetime == nullptr ||
                generation != lifetime->content_generation_ ||
                surface != lifetime->native_preview_surface_ ||
                lifetime->current_kind_ != glance::app::PreviewKind::media ||
                !lifetime->native_media_active_)
            {
                return;
            }
            if (status != glance::contracts::native_preview::Status::success)
            {
                glance::contracts::log_event(
                    L"Native media host failed during " +
                    std::wstring(native_preview_status_name(status)) + L" (status " +
                    std::to_wstring(static_cast<std::uint32_t>(status)) + L").");
                lifetime->release_native_preview_surface();
                if (lifetime->current_index_ < lifetime->files_.size())
                {
                    lifetime->present_generic(lifetime->files_[lifetime->current_index_]);
                }
                return;
            }
            lifetime->native_preview_ready_ = true;
            lifetime->update_native_preview_bounds();
            lifetime->update_native_preview_visibility();
            lifetime->media_timer_.Start();
        }));
    }

    fire_and_forget MainWindow::apply_native_media_component_settings_async(
        std::shared_ptr<glance::app::NativePreviewSurface> surface,
        std::wstring component_id,
        std::uint64_t generation)
    {
        if (surface == nullptr || component_id.empty())
        {
            co_return;
        }
        co_await resume_background();
        const auto settings = glance::app::component_setting_values(component_id);
        if (!settings.empty())
        {
            static_cast<void>(surface->media_set_settings(settings, generation));
        }
    }

    fire_and_forget MainWindow::query_native_media_state_async(
        std::shared_ptr<glance::app::NativePreviewSurface> surface,
        std::uint64_t generation)
    {
        const auto weak = get_weak();
        const auto dispatcher = DispatcherQueue();
        co_await resume_background();
        const auto state = surface->media_state();
        static_cast<void>(dispatcher.TryEnqueue([
            weak,
            surface = std::move(surface),
            state,
            generation]() mutable {
            const auto lifetime = weak.get();
            if (lifetime == nullptr ||
                generation != lifetime->content_generation_ ||
                surface != lifetime->native_preview_surface_ ||
                !lifetime->native_media_active_)
            {
                return;
            }
            lifetime->native_media_query_in_flight_ = false;
            if (!state.has_value())
            {
                return;
            }
            if ((state->flags &
                 glance::contracts::native_preview::media_state_failed) != 0)
            {
                std::wostringstream details;
                details << L"Native media host reported a playback failure (reason "
                    << state->failure_kind << L", HRESULT 0x" << std::hex
                    << std::uppercase
                    << static_cast<std::uint32_t>(state->failure_hresult) << L").";
                glance::contracts::log_event(details.str());
                lifetime->release_native_preview_surface();
                if (lifetime->current_index_ < lifetime->files_.size())
                {
                    lifetime->present_generic(lifetime->files_[lifetime->current_index_]);
                }
                return;
            }

            const bool interacted = state->interaction_generation !=
                lifetime->native_media_state_.interaction_generation;
            lifetime->native_media_state_ = *state;
            if (interacted)
            {
                lifetime->show_media_controls();
            }
            const bool ready = (state->flags &
                glance::contracts::native_preview::media_state_ready) != 0;
            if (ready)
            {
                if (!lifetime->native_media_dimensions_applied_)
                {
                    lifetime->native_media_dimensions_applied_ = true;
                    if (state->video_width != 0 && state->video_height != 0)
                    {
                        lifetime->media_dimensions_ =
                            std::to_wstring(state->video_width) + L" x " +
                            std::to_wstring(state->video_height);
                    }
                    lifetime->update_media_footer();
                    if (state->video_width != 0 && state->video_height != 0)
                    {
                        lifetime->auto_fit_window_to_content(state->video_width, state->video_height);
                    }
                    lifetime->reveal_deferred_preview();
                }
            }

            const double duration = std::max(
                0.0,
                static_cast<double>(state->duration_ticks) / 10000000.0);
            const double position = std::clamp(
                static_cast<double>(state->position_ticks) / 10000000.0,
                0.0,
                duration);
            lifetime->updating_media_position_ = true;
            lifetime->MediaSeekSlider().Maximum(std::max(1.0, duration));
            lifetime->MediaSeekSlider().Value(std::min(position, std::max(1.0, duration)));
            lifetime->updating_media_position_ = false;
            lifetime->MediaTimeText().Text(
                format_media_duration(position) + L" / " +
                format_media_duration(duration));
            const bool playing = (state->flags &
                glance::contracts::native_preview::media_state_playing) != 0;
            const bool muted = (state->flags &
                glance::contracts::native_preview::media_state_muted) != 0;
            lifetime->MediaPlayPauseIcon().Glyph(
                playing ? L"\xE769" : L"\xE768");
            lifetime->MediaMuteIcon().Glyph(
                muted || state->volume_percent == 0 ? L"\xE74F" : L"\xE767");
            lifetime->update_native_preview_visibility();
            if (playing && lifetime->MediaControlsOverlay().Opacity() > 0.0 &&
                !interacted)
            {
                ++lifetime->media_controls_idle_ticks_;
                if (lifetime->media_controls_idle_ticks_ >= 10)
                {
                    lifetime->MediaControlsOverlay().Opacity(0.0);
                    lifetime->MediaControlsOverlay().IsHitTestVisible(false);
                    lifetime->update_native_preview_occlusions();
                }
            }
        }));
    }

    fire_and_forget MainWindow::send_native_media_control_async(
        std::shared_ptr<glance::app::NativePreviewSurface> surface,
        NativeMediaControl control,
        std::int64_t value)
    {
        if (surface == nullptr)
        {
            co_return;
        }
        const auto lifetime = get_strong();
        const apartment_context ui;
        const auto generation = content_generation_;
        ++native_media_controls_pending_;
        co_await resume_background();
        bool success = false;
        switch (control)
        {
        case NativeMediaControl::play:
            success = surface->media_play();
            break;
        case NativeMediaControl::pause:
            success = surface->media_pause();
            break;
        case NativeMediaControl::seek:
            success = surface->media_seek(value);
            break;
        case NativeMediaControl::volume:
            success = surface->media_set_volume(
                static_cast<std::uint32_t>(std::clamp<std::int64_t>(value, 0, 100)));
            break;
        case NativeMediaControl::muted:
            success = surface->media_set_muted(value != 0);
            break;
        case NativeMediaControl::view_mode:
            success = surface->media_set_view_mode(value != 0);
            break;
        }
        const auto state = success ? surface->media_state() : std::nullopt;
        co_await ui;
        --native_media_controls_pending_;
        if (generation == content_generation_ && surface == native_preview_surface_)
        {
            if (state) native_media_state_ = *state;
            if (!success && cli_control_generation_ == generation)
            {
                cli_control_error_ = 8;
                cli_control_error_message_ = L"Media control was rejected";
            }
        }
    }

    fire_and_forget MainWindow::resize_native_preview_async(
        std::shared_ptr<glance::app::NativePreviewSurface> surface,
        std::uint32_t width,
        std::uint32_t height,
        std::uint32_t dpi,
        std::uint64_t request)
    {
        const auto lifetime = get_strong();
        co_await resume_background();
        if (request != native_preview_resize_request_.load(std::memory_order_acquire))
        {
            co_return;
        }
        surface->resize(width, height, dpi);
    }

    fire_and_forget MainWindow::update_native_preview_visuals_async(
        std::shared_ptr<glance::app::NativePreviewSurface> surface,
        glance::contracts::native_preview::PreviewVisuals visuals)
    {
        co_await resume_background();
        surface->set_visuals(visuals, glance::app::current_ui_language());
    }

    void MainWindow::update_native_preview_visibility() noexcept
    {
        if (!native_preview_surface_) return;
        DWORD cloaked{};
        static_cast<void>(DwmGetWindowAttribute(window_, DWMWA_CLOAKED, &cloaked, sizeof(cloaked)));
        const bool media_ready = !native_media_active_ ||
            (native_media_state_.flags & glance::contracts::native_preview::media_state_ready) != 0;
        native_preview_surface_->set_visible(visible_ && !defer_auto_fit_show_ &&
            !xaml_modal_overlay_active_ && native_preview_ready_ && media_ready &&
            IsWindowVisible(window_) && cloaked == 0);
    }

    void MainWindow::update_native_preview_bounds() noexcept
    {
        if (native_preview_surface_ == nullptr)
        {
            return;
        }
        try
        {
            const auto panel = native_media_active_
                ? MediaPanel()
                : NativeDocumentPanel();
            const auto xaml_root = panel.XamlRoot();
            if (xaml_root == nullptr)
            {
                return;
            }
            const auto origin = panel
                .TransformToVisual(nullptr)
                .TransformPoint({ 0.0F, 0.0F });
            const double scale = xaml_root.RasterizationScale();
            const auto width = static_cast<std::uint32_t>(std::max(
                0.0,
                std::round(panel.ActualWidth() * scale)));
            const auto height = static_cast<std::uint32_t>(std::max(
                0.0,
                std::round(panel.ActualHeight() * scale)));
            native_preview_surface_->set_bounds(
                static_cast<int>(std::lround(origin.X * scale)),
                static_cast<int>(std::lround(origin.Y * scale)),
                static_cast<int>(width),
                static_cast<int>(height));
            update_native_preview_occlusions();
            if (native_preview_ready_ && width != 0 && height != 0)
            {
                const auto request = native_preview_resize_request_.fetch_add(
                    1,
                    std::memory_order_acq_rel) + 1;
                resize_native_preview_async(
                    native_preview_surface_,
                    width,
                    height,
                    GetDpiForWindow(window_),
                    request);
            }
        }
        catch (...)
        {
        }
    }

    void MainWindow::update_native_preview_occlusions() noexcept
    {
        if (native_preview_surface_ == nullptr)
        {
            return;
        }
        try
        {
            const auto panel = native_media_active_
                ? MediaPanel()
                : NativeDocumentPanel();
            const auto xaml_root = panel.XamlRoot();
            if (xaml_root == nullptr)
            {
                return;
            }
            const double scale = xaml_root.RasterizationScale();
            std::vector<RECT> rectangles;
            const auto append = [&](FrameworkElement const& element) {
                if (element.Visibility() != Visibility::Visible ||
                    element.Opacity() <= 0.0 ||
                    element.ActualWidth() <= 0.0 || element.ActualHeight() <= 0.0)
                {
                    return;
                }
                const auto origin = element
                    .TransformToVisual(panel)
                    .TransformPoint({ 0.0F, 0.0F });
                rectangles.push_back({
                    static_cast<LONG>(std::floor(origin.X * scale)),
                    static_cast<LONG>(std::floor(origin.Y * scale)),
                    static_cast<LONG>(std::ceil(
                        (origin.X + static_cast<float>(element.ActualWidth())) * scale)),
                    static_cast<LONG>(std::ceil(
                        (origin.Y + static_cast<float>(element.ActualHeight())) * scale)) });
            };
            if (!preview_notices_.empty()) append(PreviewNoticeStack());
            if (native_media_active_)
            {
                append(MediaControlsOverlay());
            }
            if (fullscreen_ && fullscreen_title_visible_)
            {
                append(PreviewTitleBar());
            }
            if (fullscreen_ && fullscreen_footer_visible_)
            {
                append(PreviewFooterBar());
            }
            native_preview_surface_->set_occlusions(rectangles);
        }
        catch (...)
        {
        }
    }

    void MainWindow::present_file(
        std::uint32_t index,
        std::optional<glance::app::PreviewKind> known_kind,
        std::wstring effective_extension)
    {
        if (index >= files_.size())
        {
            return;
        }
        cancel_format_identification();
        effective_extension_ = std::move(effective_extension);
        if (index != current_index_)
        {
            preview_navigation_.clear();
            preview_forward_navigation_.clear();
            pending_folder_selection_path_.clear();
            pending_folder_scroll_offset_valid_ = false;
            update_preview_navigation_ui();
        }
        window_placement_identity_ = {};
        if (index != current_index_ || current_text_path_ != files_[index].path)
        {
            text_monitor_enabled_ = false;
            text_refresh_requested_ = false;
            ++text_monitor_epoch_;
            TextMonitorButton().IsChecked(false);
        }
        close_text_search();
        release_component_view();
        release_native_preview_surface();
        if (component_preparation_cancellation_)
        {
            component_preparation_cancellation_->store(true);
            component_preparation_cancellation_.reset();
        }
        if (shell_file_cancellation_)
        {
            shell_file_cancellation_->store(true, std::memory_order_release);
            shell_file_cancellation_.reset();
        }
        if (image_load_operation_ != nullptr)
        {
            try
            {
                if (image_load_operation_.Status() == Windows::Foundation::AsyncStatus::Started)
                {
                    image_load_operation_.Cancel();
                }
            }
            catch (...)
            {
            }
            image_load_operation_ = nullptr;
        }
        cancel_gallery_preloads();
        auto previous_component_preview = std::move(active_component_preview_);
        auto previous_component_file_directory =
            std::move(active_component_file_directory_);
        auto previous_component_refinement = std::move(active_component_refinement_);
        active_component_web_preview_.reset();
        exclude_right_click_navigation_ = false;
        component_refinement_text_.clear();
        component_refinement_started_ = false;
        cancel_pdf_render();
        cancel_archive_icon_load();
        hide_password_prompt();
        current_index_ = index;
        component_loading_language_.clear();
        basic_info_mode_ = false;
        content_preview_kind_ = glance::app::PreviewKind::generic;
        archive_render_state_.reset();
        active_file_directory_descriptor_ = {};
        active_file_directory_columns_.clear();
        archive_preview_is_directory_ = false;
        archive_entry_compressed_size_available_ = false;
        update_archive_header_state();
        update_preview_mode_button();
        dismiss_preview_info_bar();
        pdf_thumbnail_selection_updating_ = true;
        PdfThumbnailList().Items().Clear();
        PdfOutlineTree().RootNodes().Clear();
        pdf_thumbnail_selection_updating_ = false;
        PdfThumbnailList().Visibility(Visibility::Visible);
        PdfOutlineTree().Visibility(Visibility::Collapsed);
        PdfThumbnailsButton().IsChecked(true);
        PdfOutlineButton().IsChecked(false);
        PdfOutlineButton().IsEnabled(false);
        pdf_thumbnail_items_built_ = 0;
        pdf_outline_.clear();
        pdf_panning_ = false;
        pdf_page_index_ = 0;
        pdf_page_count_ = 0;
        const auto& file = files_[index];
        gallery_media_kind_ = !file.is_filesystem || file.path.empty()
            ? glance::contracts::components::GalleryMediaKind::none
            : glance::app::gallery_media_kind(file.path);
        const auto media_preferences = glance::app::load_media_preview_preferences();
        middle_click_gallery_enabled_ = media_preferences.middle_click_gallery_mode;
        loop_gallery_enabled_ = media_preferences.loop_gallery_scrolling;
        gallery_same_extension_only_ = media_preferences.gallery_same_extension_only;
        const auto generation = ++content_generation_;
        update_title_text();
        text_line_endings_.clear();
        image_pixel_width_ = 0;
        image_pixel_height_ = 0;
        image_bits_per_pixel_ = 0;
        image_taken_time_.clear();
        image_capture_parameters_.clear();
        image_color_info_.clear();
        image_capture_device_.clear();
        media_dimensions_.clear();
        media_color_info_.clear();
        media_playback_info_.clear();
        media_playback_item_ = nullptr;
        media_playback_generation_ = 0;
        footer_access_mode_.clear();
        footer_access_loaded_ = false;
        footer_access_requested_ = false;
        update_footer_metadata();
        request_footer_access_if_needed();

        const bool from_explorer = source_kind_ == 1;
        OpenFolderButton().Visibility(from_explorer ? Visibility::Collapsed : Visibility::Visible);
        const bool open_target_available = file.is_filesystem
            ? !file.path.empty()
            : !file.parsing_name.empty();
        OpenDefaultButton().Visibility(
            open_target_available ? Visibility::Visible : Visibility::Collapsed);

        if (file.is_cloud_placeholder)
        {
            current_kind_ = glance::app::PreviewKind::generic;
            present_generic(file);
            return;
        }

        if (file.path.empty())
        {
            current_kind_ = glance::app::PreviewKind::generic;
            present_generic(file);
            if (!file.is_filesystem &&
                !file.parsing_name.empty() &&
                (file.attributes & FILE_ATTRIBUTE_DIRECTORY) == 0)
            {
                ComponentLoadingText().Text(glance::app::localize(L"LoadingDeviceFile"));
                ComponentLoadingText().Visibility(Visibility::Visible);
                shell_file_cancellation_ = std::make_shared<std::atomic_bool>(false);
                materialize_shell_file_async(
                    index,
                    file.parsing_name,
                    file.display_name,
                    file.shell_id_list,
                    generation,
                    shell_file_cancellation_);
            }
            return;
        }

        if ((file.attributes & FILE_ATTRIBUTE_DIRECTORY) != 0)
        {
            window_placement_identity_ = glance::app::WindowPlacementIdentity::builtin(glance::app::PreviewKind::archive);
            folder_preview_preferences_ = glance::app::load_folder_preview_preferences();
            archive_preview_is_directory_ = true;
            update_archive_header_state();
            content_preview_kind_ = glance::app::PreviewKind::archive;
            update_preview_mode_button();
            current_kind_ = glance::app::PreviewKind::archive;
            show_content_panel(current_kind_);
            ArchiveStatusText().Text(glance::app::localize(L"LoadingFolder"));
            ArchiveEntryTree().RootNodes().Clear();
            FolderEntryList().Items().Clear();
            load_directory_async(file.path, generation);
            return;
        }

        const auto kind = known_kind
            ? *known_kind
            : glance::app::resolve_preview_kind(file.path);
        if (kind == glance::app::PreviewKind::component)
        {
            present_generic(file, false, false);
            window_placement_identity_ = {};
            content_preview_kind_ = kind;
            current_kind_ = kind;
            update_preview_mode_button();
            load_component_async(file.path, generation);
            return;
        }
        present_resolved_file(file, kind, generation);
    }

    fire_and_forget MainWindow::probe_preview_async(
        glance::app::PreviewFile file,
        std::uint64_t generation)
    {
        const auto weak = get_weak();
        const auto dispatcher = DispatcherQueue();
        try
        {
            co_await resume_background();
            const auto kind = glance::app::resolve_preview_kind(file.path) == glance::app::PreviewKind::generic
                ? glance::app::probe_preview_kind(file.path)
                : (glance::app::can_decode_text_sample(file.path) ? glance::app::PreviewKind::text : glance::app::PreviewKind::generic);
            static_cast<void>(dispatcher.TryEnqueue(
                [weak, file = std::move(file), kind, generation] {
                    const auto self = weak.get();
                    if (self == nullptr || generation != self->content_generation_ ||
                        self->current_kind_ != glance::app::PreviewKind::generic)
                    {
                        return;
                    }
                    if (kind != glance::app::PreviewKind::generic)
                        self->present_resolved_file(file, kind, generation);
                    self->restore_resolved_window_placement(generation);
                }));
        }
        catch (...)
        {
            static_cast<void>(dispatcher.TryEnqueue([weak, generation] {
                if (const auto self = weak.get(); self && generation == self->content_generation_)
                    self->restore_resolved_window_placement(generation);
            }));
        }
    }

    void MainWindow::present_resolved_file(
        const glance::app::PreviewFile& file,
        glance::app::PreviewKind kind,
        std::uint64_t generation)
    {
        if (!active_component_preview_)
            window_placement_identity_ = glance::app::WindowPlacementIdentity::builtin(kind,
                glance::app::gallery_media_kind(file.path) == glance::contracts::components::GalleryMediaKind::audio);
        content_preview_kind_ = kind;
        update_preview_mode_button();
        current_kind_ = kind;
        switch (kind)
        {
        case glance::app::PreviewKind::text:
            present_text(file, false);
            break;
        case glance::app::PreviewKind::markdown:
            present_text(file, true);
            break;
        case glance::app::PreviewKind::web:
            present_text(file, false, true);
            break;
        case glance::app::PreviewKind::image:
        {
            show_content_panel(kind);
            image_zoom_map_enabled_ =
                glance::app::load_media_preview_preferences().show_image_zoom_map;
            image_rotation_ = 0;
            image_scale_x_ = 1.0;
            image_scale_y_ = 1.0;
            image_panning_ = false;
            image_pixel_width_ = 0;
            image_pixel_height_ = 0;
            image_full_resolution_path_ = file.path;
            image_full_resolution_requested_ = false;
            image_bits_per_pixel_ = 0;
            image_metadata_.clear();
            image_metadata_json_.clear();
            image_taken_time_.clear();
            image_capture_parameters_.clear();
            image_color_info_.clear();
            image_capture_device_.clear();
            image_metadata_visible_ = false;
            ImageTransform().Rotation(image_rotation_);
            ImageTransform().ScaleX(image_scale_x_);
            ImageTransform().ScaleY(image_scale_y_);
            update_image_transform_controls();
            ImagePreview().Source(nullptr);
            ImageExifButton().IsChecked(false);
            ImageMetadataText().Blocks().Clear();
            ImageMetadataOverlay().Visibility(Visibility::Collapsed);
            ImageZoomMapOverlay().Visibility(Visibility::Collapsed);
            fit_image_to_viewport();
            bool first_frame_presented{};
            if (pending_gallery_image_ &&
                gallery_image_cache_key(pending_gallery_image_->file) ==
                    gallery_image_cache_key(file))
            {
                image_pixel_width_ = pending_gallery_image_->pixel_width;
                image_pixel_height_ = pending_gallery_image_->pixel_height;
                ImagePreview().Source(pending_gallery_image_->bitmap);
                fit_image_to_viewport();
                update_footer_metadata();
                auto_fit_window_to_content(image_pixel_width_, image_pixel_height_);
                first_frame_presented = true;
            }
            pending_gallery_image_.reset();
            image_load_operation_ = load_image_async(
                file.path,
                generation,
                first_frame_presented);
            if (glance::app::footer_field_enabled(
                    footer_preferences_, glance::app::FooterField::media_info))
            {
                load_image_media_info_async(file.path, generation);
            }
            load_image_metadata_async(
                files_[current_index_].path,
                generation,
                active_component_preview_);
            break;
        }
        case glance::app::PreviewKind::media:
            show_content_panel(kind);
            native_media_active_ = false;
            media_is_audio_ = gallery_media_kind_ ==
                glance::contracts::components::GalleryMediaKind::audio;
            media_seek_wheel_delta_ = 0;
            media_volume_wheel_delta_ = 0;
            {
                const auto preferences = glance::app::load_media_preview_preferences();
                MediaVolumeSlider().Value(
                    media_is_audio_
                        ? preferences.audio_volume_percent
                        : preferences.video_volume_percent);
                reverse_media_seek_wheel_ = preferences.reverse_seek_wheel;
            }
            MediaCoverImage().Source(nullptr);
            MediaCoverImage().Visibility(Visibility::Collapsed);
            MediaCoverPlaceholder().Visibility(Visibility::Visible);
            MediaTitleText().Text(file.display_name);
            MediaAlbumText().Text(L"");
            MediaArtistText().Text(L"");
            media_dimensions_.clear();
            media_color_info_.clear();
            media_playback_info_.clear();
            media_playback_item_ = nullptr;
            media_playback_generation_ = 0;
            media_controls_idle_ticks_ = 0;
            show_media_controls();
            load_media_async(file.path, generation);
            break;
        case glance::app::PreviewKind::document:
            show_content_panel(kind);
            PdfPageImage().Source(nullptr);
            pdf_wheel_delta_ = 0;
            PdfPageText().Text(glance::app::localize(L"Loading"));
            PdfLoadingText().Text(glance::app::localize(L"LoadingPdf"));
            PdfLoadingText().Visibility(Visibility::Visible);
            PdfLoadingOverlay().Visibility(Visibility::Visible);
            load_pdf_async(file.path, generation);
            break;
        default:
            present_generic(file, true, true);
            break;
        }
    }

    void MainWindow::present_generic(
        const glance::app::PreviewFile& file,
        bool allow_text_preview,
        bool allow_advanced_info)
    {
        if (!basic_info_mode_)
            window_placement_identity_ = glance::app::WindowPlacementIdentity::builtin(glance::app::PreviewKind::generic);
        auto previous_component_preview = std::move(active_component_preview_);
        auto previous_component_file_directory =
            std::move(active_component_file_directory_);
        auto previous_component_refinement = std::move(active_component_refinement_);
        active_component_web_preview_.reset();
        exclude_right_click_navigation_ = false;
        active_file_directory_descriptor_ = {};
        active_file_directory_columns_.clear();
        component_refinement_text_.clear();
        component_refinement_started_ = false;
        current_kind_ = glance::app::PreviewKind::generic;
        show_content_panel(glance::app::PreviewKind::generic);
        FileNameText().Text(file.display_name);
        FilePathText().Text(
            file.is_filesystem ? file.path : file.parsing_name);
        update_generic_file_metadata();
        GenericFileIconImage().Source(nullptr);
        GenericFileIconImage().Visibility(Visibility::Collapsed);
        GenericFileFallbackIcon().Visibility(Visibility::Visible);
        GenericPropertiesRows().Children().Clear();
        GenericPropertiesRows().RowDefinitions().Clear();
        GenericPanel().ChangeView(0.0, 0.0, nullptr, true);
        generic_file_information_ready_ = false;
        generic_file_information_loading_ = false;
        generic_file_information_.clear();
        generic_file_header_.clear();
        if (effective_extension_.empty()) format_identification_information_.clear();
        guessed_extension_.clear();
        PreviewAsGuessedFormatButton().Visibility(Visibility::Collapsed);
        GenericAdvancedInfoPanel().Visibility(Visibility::Collapsed);
        generic_preview_preferences_ = glance::app::load_generic_preview_preferences();
        GenericAdvancedInfoButton().IsChecked(generic_preview_preferences_.show_advanced_info);
        LoadCloudFileButton().Visibility(file.is_cloud_placeholder ? Visibility::Visible : Visibility::Collapsed);
        const bool advanced_info_available =
            allow_advanced_info && file.is_filesystem && !file.path.empty() &&
            !file.is_cloud_placeholder &&
            (file.attributes & FILE_ATTRIBUTE_DIRECTORY) == 0;
        if (allow_text_preview && file.is_filesystem && !file.path.empty() &&
            !file.is_cloud_placeholder && (file.attributes & FILE_ATTRIBUTE_DIRECTORY) == 0 &&
            generic_probe_generation_ != content_generation_)
        {
            generic_probe_generation_ = content_generation_;
            probe_preview_async(file, content_generation_);
        }
        GenericAdvancedInfoButton().Visibility(
            advanced_info_available ? Visibility::Visible : Visibility::Collapsed);
        ErrorText().Visibility(Visibility::Collapsed);
        ComponentLoadingText().Visibility(Visibility::Collapsed);
        const auto icon_path = file.is_filesystem ? file.path : file.parsing_name;
        if (!icon_path.empty())
        {
            load_generic_icon_async(
                icon_path,
                (file.attributes & FILE_ATTRIBUTE_DIRECTORY) != 0,
                file.is_cloud_placeholder || !file.is_filesystem,
                content_generation_);
        }
        if (advanced_info_available && generic_preview_preferences_.show_advanced_info)
        {
            load_generic_file_info_async(file.path, content_generation_);
        }
        if (advanced_info_available && effective_extension_.empty() && glance::app::has_file_format_identifier())
            identify_format_async(file.path, content_generation_);
        update_footer_metadata();
        if (allow_text_preview || allow_advanced_info)
        {
            restore_resolved_window_placement(content_generation_);
        }
    }

    fire_and_forget MainWindow::materialize_shell_file_async(
        std::uint32_t index,
        std::wstring parsing_name,
        std::wstring display_name,
        std::vector<std::uint8_t> shell_id_list,
        std::uint64_t generation,
        std::shared_ptr<std::atomic_bool> cancellation)
    {
        const auto lifetime = get_strong();
        const auto dispatcher = DispatcherQueue();
        co_await resume_background();
        auto result = glance::app::materialize_shell_file(
            parsing_name,
            display_name,
            shell_id_list,
            cancellation);
        static_cast<void>(dispatcher.TryEnqueue([
            lifetime,
            index,
            generation,
            cancellation = std::move(cancellation),
            result = std::move(result)]() mutable {
            if (generation != lifetime->content_generation_ ||
                index >= lifetime->files_.size() ||
                cancellation != lifetime->shell_file_cancellation_)
            {
                return;
            }
            lifetime->shell_file_cancellation_.reset();
            if (result.cancelled)
            {
                return;
            }
            if (result.path.empty() || result.lease == nullptr)
            {
                glance::contracts::log_event(
                    L"Shell item materialization failed at " +
                    result.error_stage + L": " +
                    std::to_wstring(result.error));
                lifetime->ComponentLoadingText().Visibility(Visibility::Collapsed);
                lifetime->ErrorText().Text(
                    glance::app::localize(L"DeviceFileReadError"));
                lifetime->ErrorText().Visibility(Visibility::Visible);
                return;
            }

            auto& file = lifetime->files_[index];
            file.path = std::move(result.path);
            file.materialized_lease = std::move(result.lease);
            file.size = result.size;
            if (result.creation_time != 0)
            {
                file.creation_time = result.creation_time;
            }
            if (result.last_write_time != 0)
            {
                file.last_write_time = result.last_write_time;
            }
            lifetime->present_file(index);
        }));
    }

    fire_and_forget MainWindow::load_generic_icon_async(
        std::wstring path,
        bool is_folder,
        bool use_file_attributes,
        std::uint64_t generation)
    {
        const auto lifetime = get_strong();
        const auto dispatcher = DispatcherQueue();
        co_await resume_background();
        auto bitmap = glance::app::load_shell_icon(path, is_folder, 64, use_file_attributes);
        if (bitmap == nullptr)
        {
            co_return;
        }
        static_cast<void>(dispatcher.TryEnqueue([lifetime, bitmap = std::move(bitmap), generation]() {
            if (generation != lifetime->content_generation_ ||
                lifetime->current_kind_ != glance::app::PreviewKind::generic)
            {
                return;
            }
            try
            {
                const auto source = glance::app::create_shell_icon_source(*bitmap);
                if (source == nullptr)
                {
                    return;
                }
                lifetime->GenericFileIconImage().Source(source);
                lifetime->GenericFileIconImage().Visibility(Visibility::Visible);
                lifetime->GenericFileFallbackIcon().Visibility(Visibility::Collapsed);
            }
            catch (...)
            {
            }
        }));
    }

    fire_and_forget MainWindow::load_generic_file_info_async(std::wstring path, std::uint64_t generation)
    {
        if (generic_file_information_loading_ || generic_file_information_ready_) co_return;
        generic_file_information_loading_ = true;
        const auto lifetime = get_strong();
        const auto dispatcher = DispatcherQueue();
        co_await resume_background();
        auto info = glance::app::load_generic_file_info(path);
        static_cast<void>(dispatcher.TryEnqueue([lifetime, generation, info = std::move(info)]() mutable {
            if (generation != lifetime->content_generation_ ||
                lifetime->current_kind_ != glance::app::PreviewKind::generic)
            {
                return;
            }
            lifetime->generic_file_information_loading_ = false;
            lifetime->generic_file_information_ready_ = true;
            lifetime->generic_file_information_ = std::move(info.fields);
            lifetime->generic_file_header_ = std::move(info.header);
            lifetime->generic_file_header_size_ = info.header_size;
            lifetime->update_generic_information();
        }));
    }

    fire_and_forget MainWindow::load_footer_access_async(std::wstring path, std::uint64_t generation)
    {
        const auto lifetime = get_strong();
        const auto dispatcher = DispatcherQueue();
        co_await resume_background();
        auto access = glance::app::load_file_access_mode(path);
        static_cast<void>(dispatcher.TryEnqueue(
            [lifetime, generation, access = std::move(access)]() mutable {
                if (generation != lifetime->content_generation_)
                {
                    return;
                }
                lifetime->footer_access_requested_ = false;
                lifetime->footer_access_loaded_ = true;
                lifetime->footer_access_mode_ = access.value_or(L"--");
                lifetime->update_footer_metadata();
            }));
    }

    bool MainWindow::prepare_text_preview(
        const glance::app::PreviewFile& file,
        bool markdown,
        bool web)
    {
        stop_text_monitor();
        set_text_loading(true);
        clear_web_view_content();
        glance::app::cancel_text_preview_read(current_text_reader_);
        reset_json_preview();
        reset_csv_preview();
        if (!ensure_text_editor())
        {
            set_text_loading(false);
            show_provider_error(
                text_editor_ != nullptr
                    ? text_editor_->error()
                    : L"Unable to initialize the text preview.",
                content_generation_);
            return false;
        }
        current_kind_ = web
            ? glance::app::PreviewKind::web
            : markdown
                ? glance::app::PreviewKind::markdown
                : glance::app::PreviewKind::text;
        current_text_.clear();
        text_line_endings_.clear();
        current_text_path_ = file.path;
        current_text_markdown_ = markdown;
        current_text_web_ = web;
        const auto format_path = effective_extension_.empty() ? file.path : L"preview" + effective_extension_;
        current_text_json_ = !markdown && !web && json_preview_path(format_path);
        current_text_csv_ = !markdown && !web && _wcsicmp(std::filesystem::path(format_path).extension().c_str(), L".csv") == 0;
        csv_table_available_ = current_text_csv_;
        current_text_json_lines_ = current_text_json_ && json_lines_path(format_path);
        json_tree_available_ = current_text_json_;
        text_preferences_ = glance::app::load_text_preferences();
        json_tree_mode_ = current_text_json_ && text_preferences_.json_default_tree;
        csv_table_mode_ = current_text_csv_ && text_preferences_.csv_default_table;
        web_preview_available_ =
            (markdown || web) && glance::app::webview_runtime_available();
        if (web_preview_ != nullptr)
        {
            web_preview_.DefaultBackgroundColor(
                web
                    ? Windows::UI::Color{ 255, 255, 255, 255 }
                    : Windows::UI::Color{ 0, 0, 0, 0 });
        }
        current_text_reader_.reset();
        current_text_has_more_ = false;
        text_chunk_loading_ = true;
        current_text_encoding_ = glance::app::TextEncoding::automatic;
        markdown_preview_ = web_preview_available_ && (!markdown || text_preferences_.markdown_default_preview);
        EncodingSelector().Content(box_value(glance::app::localize(L"EncodingDetecting")));
        apply_text_preferences();
        text_editor_->clear();
        text_editor_->set_file_path(format_path);
        text_editor_->set_preferences(
            text_preferences_,
            syntax_highlighting_,
            RootGrid().ActualTheme() == ElementTheme::Dark);
        show_content_panel(current_kind_);
        const bool component_web =
            web && active_component_web_preview_ != nullptr;
        MarkdownModeButtons().Visibility(
            web_preview_available_ && !component_web
                ? Visibility::Visible
                : Visibility::Collapsed);
        JsonModeButtons().Visibility(
            current_text_json_ ? Visibility::Visible : Visibility::Collapsed);
        MarkdownPreviewButton().IsEnabled(web_preview_available_);
        MarkdownCodeButton().IsEnabled(true);
        set_markdown_preview_mode(markdown_preview_);
        if (current_text_json_)
        {
            set_json_tree_mode(text_preferences_.json_default_tree);
        }
        if (current_text_csv_) set_csv_table_mode(text_preferences_.csv_default_table);
        if (web_preview_available_)
        {
            if (web_preview_ != nullptr)
            {
                web_preview_.Opacity(0.0);
            }
            if (markdown && !web_view_ready_)
            {
                initialize_markdown_web_view_async(content_generation_);
            }
        }
        return true;
    }

    void MainWindow::present_text(
        const glance::app::PreviewFile& file,
        bool markdown,
        bool web)
    {
        if (!prepare_text_preview(file, markdown, web))
        {
            return;
        }
        if (web && web_preview_available_)
        {
            render_web_document_async(file.path, content_generation_);
        }
        if (web && active_component_web_preview_ != nullptr)
        {
            set_text_loading(false);
            return;
        }
        if (current_text_json_)
        {
            start_json_preview(
                file.path,
                content_generation_,
                current_text_encoding_);
        }
        if (current_text_csv_) start_csv_preview(file.path, content_generation_, current_text_encoding_);
        load_text_async(file.path, markdown, web, content_generation_, current_text_encoding_);
    }

    fire_and_forget MainWindow::load_text_async(
        std::wstring path,
        bool markdown,
        bool web,
        std::uint64_t generation,
        glance::app::TextEncoding encoding)
    {
        stop_text_monitor();
        glance::app::cancel_text_preview_read(current_text_reader_);
        text_chunk_loading_ = true;
        current_text_has_more_ = false;
        current_text_reader_.reset();
        const auto lifetime = get_strong();
        const auto dispatcher = DispatcherQueue();
        const bool monitor = text_monitor_enabled_ && !markdown && !web && !current_text_json_ && !current_text_csv_;
        text_reader_monitored_ = monitor;
        co_await resume_background();
        const auto initial_bytes = markdown
            ? static_cast<std::size_t>(initial_markdown_preview_bytes)
            : text_chunk_bytes;
        auto preview = glance::app::load_text_preview(path, initial_bytes, encoding, monitor);
        static_cast<void>(dispatcher.TryEnqueue(
            [lifetime, preview = std::move(preview), markdown, web, generation]() mutable {
                lifetime->apply_text_preview(
                    std::move(preview),
                    markdown,
                    web,
                    generation);
            }));
    }

    Windows::Foundation::IAsyncAction MainWindow::load_image_async(
        std::wstring path,
        std::uint64_t generation,
        bool first_frame_presented,
        bool full_resolution)
    {
        const auto lifetime = get_strong();
        const auto dispatcher = DispatcherQueue();
        auto cancellation = co_await winrt::get_cancellation_token();
        cancellation.enable_propagation();
        const auto request = ++image_load_request_;
        const double scale = ImagePanel().XamlRoot() != nullptr
            ? ImagePanel().XamlRoot().RasterizationScale() : 1.0;
        const auto decode_extent = std::clamp(
            std::max(ImageScroller().ActualWidth(), ImageScroller().ActualHeight()) * scale,
            1024.0, 8192.0);
        try
        {
            const auto file = co_await Windows::Storage::StorageFile::GetFileFromPathAsync(path);
            const auto properties = co_await file.Properties().GetImagePropertiesAsync();
            const auto stream = co_await file.OpenReadAsync();
            Microsoft::UI::Xaml::Media::Imaging::BitmapImage bitmap;
            const auto longest_side = std::max(properties.Width(), properties.Height());
            if (!full_resolution && longest_side > decode_extent && properties.Width() != 0)
            {
                bitmap.DecodePixelWidth(std::max(1, static_cast<int>(
                    properties.Width() * decode_extent / longest_side)));
            }
            co_await bitmap.SetSourceAsync(stream);
            const auto width = properties.Width() != 0 ? properties.Width() : static_cast<std::uint32_t>(bitmap.PixelWidth());
            const auto height = properties.Height() != 0 ? properties.Height() : static_cast<std::uint32_t>(bitmap.PixelHeight());
            static_cast<void>(dispatcher.TryEnqueue([
                lifetime,
                bitmap,
                generation,
                width,
                height,
                request,
                first_frame_presented] {
                if (generation != lifetime->content_generation_ || request != lifetime->image_load_request_)
                {
                    return;
                }
                lifetime->image_pixel_width_ = width;
                lifetime->image_pixel_height_ = height;
                lifetime->ImagePreview().Source(bitmap);
                lifetime->update_footer_metadata();
                if (!first_frame_presented)
                {
                    lifetime->fit_image_to_viewport();
                    lifetime->auto_fit_window_to_content(width, height);
                    const auto weak = lifetime->get_weak();
                    static_cast<void>(lifetime->DispatcherQueue().TryEnqueue(
                        Microsoft::UI::Dispatching::DispatcherQueuePriority::Low,
                        [weak, generation] {
                            const auto self = weak.get();
                            if (self == nullptr ||
                                generation != self->content_generation_ ||
                                self->current_kind_ != glance::app::PreviewKind::image)
                            {
                                return;
                            }
                            self->fit_image_to_viewport();
                        }));
                }
                else
                {
                    lifetime->update_image_zoom_map();
                }
                lifetime->begin_component_refinement(generation);
            }));
        }
        catch (const hresult_canceled&)
        {
        }
        catch (const hresult_error& error)
        {
            const auto message = glance::app::localize_format(L"ImageDecodeError", { error.message() });
            static_cast<void>(dispatcher.TryEnqueue([lifetime, message, generation, request] {
                if (request == lifetime->image_load_request_)
                    lifetime->show_provider_error(message, generation);
            }));
        }
    }

    fire_and_forget MainWindow::load_image_metadata_async(
        std::wstring path,
        std::uint64_t generation,
        std::shared_ptr<void> component_preview)
    {
        const auto lifetime = get_strong();
        const auto dispatcher = DispatcherQueue();
        co_await resume_background();
        auto metadata = glance::app::load_image_metadata(path);
        if (component_preview != nullptr)
        {
            glance::app::merge_component_image_metadata(
                metadata,
                glance::app::query_component_image_metadata(component_preview));
        }
        static_cast<void>(dispatcher.TryEnqueue(
            [lifetime, metadata = std::move(metadata), generation]() mutable {
                if (generation != lifetime->content_generation_)
                {
                    return;
                }
                lifetime->image_taken_time_ = std::move(metadata.taken_time);
                auto footer = glance::app::format_image_footer_metadata(metadata);
                lifetime->image_capture_parameters_ = std::move(footer.capture_parameters);
                lifetime->image_color_info_ = std::move(footer.color_info);
                lifetime->image_capture_device_ = std::move(footer.capture_device);
                lifetime->image_metadata_ = format_image_metadata(metadata);
                lifetime->image_metadata_json_ = format_image_metadata_json(metadata);
                const auto display_text = lifetime->image_metadata_.empty()
                    ? glance::app::localize(L"NoImageMetadata")
                    : lifetime->image_metadata_;
                set_information_panel_text(
                    lifetime->ImageMetadataText(),
                    display_text,
                    !lifetime->image_metadata_.empty());
                lifetime->update_image_metadata_visibility();
                lifetime->update_footer_metadata();
            }));
    }

    fire_and_forget MainWindow::load_image_media_info_async(
        std::wstring path,
        std::uint64_t generation)
    {
        const auto lifetime = get_strong();
        const auto dispatcher = DispatcherQueue();
        co_await resume_background();
        const auto bit_depth = glance::app::load_image_bit_depth(path);
        static_cast<void>(dispatcher.TryEnqueue([lifetime, bit_depth, generation] {
            if (generation != lifetime->content_generation_ ||
                !glance::app::footer_field_enabled(
                    lifetime->footer_preferences_,
                    glance::app::FooterField::media_info))
            {
                return;
            }
            lifetime->image_bits_per_pixel_ = bit_depth;
            lifetime->update_footer_metadata();
        }));
    }

    fire_and_forget MainWindow::load_media_async(std::wstring path, std::uint64_t generation)
    {
        const auto lifetime = get_strong();
        try
        {
        const auto file = co_await Windows::Storage::StorageFile::GetFileFromPathAsync(path);
        const auto source = Windows::Media::Core::MediaSource::CreateFromStorageFile(file);
        const Windows::Media::Playback::MediaPlaybackItem playback_item(source);
        if (generation != content_generation_ ||
            state_ == glance::contracts::PreviewWindowState::closed)
        {
            co_return;
        }

            media_is_audio_ = gallery_media_kind_ ==
                glance::contracts::components::GalleryMediaKind::audio;
            AudioMetadataPanel().Visibility(media_is_audio_ ? Visibility::Visible : Visibility::Collapsed);
            MediaPreview().Visibility(media_is_audio_ ? Visibility::Collapsed : Visibility::Visible);
            if (media_is_audio_)
            {
                MediaControlsOverlay().RequestedTheme(ElementTheme::Default);
                MediaControlsOverlay().ClearValue(Border::BackgroundProperty());
                MediaPlayPauseIcon().ClearValue(IconElement::ForegroundProperty());
                MediaMuteIcon().ClearValue(IconElement::ForegroundProperty());
                MediaTimeText().ClearValue(TextBlock::ForegroundProperty());
            }
            else
            {
                MediaControlsOverlay().RequestedTheme(ElementTheme::Dark);
                MediaControlsOverlay().Background(Media::SolidColorBrush(Windows::UI::Color{ 153, 0, 0, 0 }));
                const auto white = Media::SolidColorBrush(Windows::UI::Color{ 255, 255, 255, 255 });
                MediaPlayPauseIcon().Foreground(white);
                MediaMuteIcon().Foreground(white);
                MediaTimeText().Foreground(white);
            }
            update_media_surface_background();
            initialize_media_player();
            media_playback_item_ = playback_item;
            media_playback_generation_ = generation;
            media_fallback_attempted_ = false;
            MediaControlsOverlay().IsHitTestVisible(true);
            media_player_.IsMuted(false);
            media_player_.Volume(MediaVolumeSlider().Value() / 100.0);
            const auto preferences = glance::app::load_media_preview_preferences();
            media_play_intent_ = media_is_audio_ ? preferences.autoplay_audio : preferences.autoplay_video;
            if (preferences.prefer_ffmpeg)
            {
                begin_software_media();
            }
            else
            {
                media_player_.Source(playback_item);
                if (media_play_intent_) media_player_.Play();
                media_timer_.Start();
            }

            if (media_is_audio_)
            {
                try
                {
                    const auto properties = co_await file.Properties().GetMusicPropertiesAsync();
                    if (generation != content_generation_ ||
                        state_ == glance::contracts::PreviewWindowState::closed)
                    {
                        co_return;
                    }
                    const std::wstring title = properties.Title().empty()
                        ? std::filesystem::path(path).stem().wstring()
                        : std::wstring(properties.Title());
                    std::wstring artist(properties.Artist());
                    if (artist.empty())
                    {
                        artist = std::wstring(properties.AlbumArtist());
                    }
                    MediaTitleText().Text(title);
                    MediaAlbumText().Text(properties.Album());
                    MediaArtistText().Text(artist);

                    const auto thumbnail = co_await file.GetThumbnailAsync(
                        Windows::Storage::FileProperties::ThumbnailMode::MusicView,
                        320);
                    if (generation == content_generation_ &&
                        state_ != glance::contracts::PreviewWindowState::closed &&
                        thumbnail != nullptr && thumbnail.Size() > 0)
                    {
                        Microsoft::UI::Xaml::Media::Imaging::BitmapImage bitmap;
                        co_await bitmap.SetSourceAsync(thumbnail);
                        if (generation == content_generation_)
                        {
                            MediaCoverImage().Source(bitmap);
                            MediaCoverImage().Visibility(Visibility::Visible);
                            MediaCoverPlaceholder().Visibility(Visibility::Collapsed);
                        }
                    }
                }
                catch (const hresult_error&)
                {
                    MediaTitleText().Text(std::filesystem::path(path).stem().wstring());
                }
            }
            else
            {
                try
                {
                    const auto properties = co_await file.Properties().GetVideoPropertiesAsync();
                    if (generation != content_generation_ ||
                        current_index_ >= files_.size() ||
                        state_ == glance::contracts::PreviewWindowState::closed)
                    {
                        co_return;
                    }
                    if (properties.Width() > 0 && properties.Height() > 0)
                    {
                        auto_fit_window_to_content(properties.Width(), properties.Height());
                    }
                }
                catch (const hresult_error&)
                {
                }
                reveal_deferred_preview();
            }
        }
        catch (const hresult_error& error)
        {
            if (state_ != glance::contracts::PreviewWindowState::closed)
            {
                const auto message = glance::app::localize_format(L"MediaOpenError", { error.message() });
                lifetime->show_provider_error(message, generation);
            }
        }
    }

    void MainWindow::initialize_media_player()
    {
        MediaPausedOverlay().Visibility(Visibility::Collapsed);
        Windows::Media::Playback::MediaPlayer player;
        player.IsLoopingEnabled(glance::app::load_media_preview_preferences().loop_playback);
        const auto weak = get_weak();
        const auto dispatcher = DispatcherQueue();
        player.MediaOpened([weak, dispatcher](auto const& sender, IInspectable const&) {
            try
            {
                const auto item = sender.Source().template try_as<Windows::Media::Playback::MediaPlaybackItem>();
                dispatcher.TryEnqueue([weak, sender, item] {
                    const auto self = weak.get();
                    if (!self || !item) return;
                    try
                    {
                        if (self->media_player_ != sender || self->media_playback_item_ != item ||
                            item == self->failed_system_media_item_) return;
                        self->MediaPreview().SetMediaPlayer(sender);
                        self->update_media_playback_metadata(item, self->media_playback_generation_);
                        if (self->software_media_source_ && !self->media_is_audio_)
                        {
                            const auto session = sender.PlaybackSession();
                            if (session.NaturalVideoWidth() && session.NaturalVideoHeight())
                                self->auto_fit_window_to_content(session.NaturalVideoWidth(), session.NaturalVideoHeight());
                            self->reveal_deferred_preview();
                        }
                    }
                    catch (const hresult_error& error) { self->handle_media_failure(item, error.code()); }
                });
            }
            catch (const hresult_error&) {}
        });
        player.MediaFailed([weak, dispatcher](auto const& sender,
            Windows::Media::Playback::MediaPlayerFailedEventArgs const& args) {
            try
            {
                const auto item = sender.Source().template try_as<Windows::Media::Playback::MediaPlaybackItem>();
                const HRESULT error = args.ExtendedErrorCode();
                dispatcher.TryEnqueue([weak, sender, item, error] {
                    try
                    {
                        if (const auto self = weak.get(); self && self->media_player_ == sender)
                            self->handle_media_failure(item, error);
                    }
                    catch (const hresult_error&) { glance::contracts::log_event(L"Media failure handling failed"); }
                });
            }
            catch (const hresult_error&) {}
        });
        MediaPreview().SetMediaPlayer(nullptr);
        media_player_ = std::move(player);
    }

    void MainWindow::handle_media_failure(Windows::Media::Playback::MediaPlaybackItem const& item, HRESULT error)
    try
    {
        if (!item || item != media_playback_item_ || media_playback_generation_ != content_generation_ ||
            current_index_ >= files_.size() || !visible_) return;
        if (item == failed_system_media_item_) return;
        MediaPausedOverlay().Visibility(Visibility::Collapsed);
        media_timer_.Stop();
        MediaPreview().SetMediaPlayer(nullptr);
        MediaControlsOverlay().IsHitTestVisible(false);
        if (media_fallback_attempted_ || error == E_ACCESSDENIED ||
            error == HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND) || error == HRESULT_FROM_WIN32(ERROR_PATH_NOT_FOUND) ||
            error == HRESULT_FROM_WIN32(ERROR_CANCELLED))
        {
            show_provider_error(glance::app::localize(L"MediaDecodeFailed"), content_generation_);
            return;
        }
        failed_system_media_item_ = item;
        begin_software_media();
    }
    catch (const hresult_error& failure)
    {
        glance::contracts::log_event(L"Media fallback setup failed: " + std::to_wstring(static_cast<HRESULT>(failure.code())));
    }

    void MainWindow::begin_software_media()
    {
        media_fallback_attempted_ = true;
        MediaControlsOverlay().IsHitTestVisible(false);
        const auto generation = content_generation_;
        const auto path = files_[current_index_].path;
        const auto weak = get_weak();
        const auto load = [weak, path, generation] {
            if (const auto self = weak.get(); self && self->content_generation_ == generation)
                self->load_software_media_async(path, generation, self->media_play_intent_);
        };
        const auto availability = glance::app::dependencies::host_api().query(L"ffmpeg", L"avcodec");
        if (availability == glance::contracts::dependencies::Availability::managed ||
            availability == glance::contracts::dependencies::Availability::external) load();
        else request_dependency(L"ffmpeg", load);
        reveal_deferred_preview();
    }

    fire_and_forget MainWindow::load_software_media_async(std::wstring path, std::uint64_t generation,
        bool playing)
    {
        const auto lifetime = get_strong();
        const apartment_context ui_thread;
        const auto cancellation = std::make_shared<std::atomic_bool>(false);
        software_media_opening_cancellation_ = cancellation;
        std::shared_ptr<glance::app::SoftwareMediaSource> source;
        HRESULT error = S_OK;
        co_await resume_background();
        try { source = glance::app::SoftwareMediaSource::open(path, cancellation); }
        catch (...)
        {
            error = winrt::to_hresult();
            glance::contracts::log_event(L"Software media preparation failed: " + std::to_wstring(error));
        }
        co_await ui_thread;
        if (generation != content_generation_ || cancellation->load() ||
            software_media_opening_cancellation_ != cancellation || state_ == glance::contracts::PreviewWindowState::closed)
        {
            if (source) source->cancel();
            co_return;
        }
        try
        {
            if (FAILED(error))
            {
                show_provider_error(glance::app::localize(L"MediaDecodeFailed"), generation);
                co_return;
            }
            software_media_source_ = std::move(source);
            const auto volume = MediaVolumeSlider().Value() / 100.0;
            const auto muted = media_player_.IsMuted();
            initialize_media_player();
            const auto player = media_player_;
            media_playback_item_ = Windows::Media::Playback::MediaPlaybackItem(software_media_source_->source());
            media_player_.Source(media_playback_item_);
            player.Volume(volume);
            player.IsMuted(muted);
            if (playing) player.Play();
            else player.Pause();
            MediaControlsOverlay().IsHitTestVisible(true);
            media_timer_.Start();
        }
        catch (...)
        {
            glance::contracts::log_event(L"Software media activation failed: " + std::to_wstring(static_cast<HRESULT>(winrt::to_hresult())));
            if (software_media_source_) software_media_source_->cancel();
            software_media_source_.reset();
            show_provider_error(glance::app::localize(L"MediaDecodeFailed"), generation);
        }
    }

    void MainWindow::update_media_footer()
    {
        update_footer_metadata();
    }

    void MainWindow::update_media_playback_metadata(
        const Windows::Media::Playback::MediaPlaybackItem& item,
        std::uint64_t generation)
    {
        if (generation != content_generation_ ||
            current_kind_ != glance::app::PreviewKind::media ||
            !glance::app::footer_field_enabled(
                footer_preferences_, glance::app::FooterField::media_info) ||
            media_playback_item_ == nullptr ||
            media_playback_item_ != item)
        {
            return;
        }

        try
        {
            std::vector<std::wstring> fields;
            media_color_info_.clear();
            const auto append = [&fields](std::wstring value) {
                if (!value.empty())
                {
                    fields.push_back(std::move(value));
                }
            };

            if (media_is_audio_ && !software_media_source_)
            {
                const auto tracks = item.AudioTracks();
                if (tracks.Size() > 0)
                {
                    const auto properties = tracks.GetAt(0).GetEncodingProperties();
                    if (properties.SampleRate() > 0)
                    {
                        std::wostringstream sample_rate;
                        sample_rate << std::fixed << std::setprecision(
                            properties.SampleRate() % 1000 == 0 ? 0 : 1)
                                    << properties.SampleRate() / 1000.0 << L"kHz";
                        append(sample_rate.str());
                    }
                    if (properties.BitsPerSample() > 0)
                    {
                        append(std::to_wstring(properties.BitsPerSample()) + L"-bit");
                    }
                    if (properties.ChannelCount() > 0)
                    {
                        append(glance::app::localize_format(
                            L"MediaFooterChannelsFormat",
                            { std::to_wstring(properties.ChannelCount()) }));
                    }
                    append(format_media_subtype(properties.Subtype()));
                    append(format_media_bitrate(properties.Bitrate()));
                }
            }
            else if (!media_is_audio_)
            {
                const auto tracks = item.VideoTracks();
                if (tracks.Size() > 0)
                {
                    const auto properties = tracks.GetAt(0).GetEncodingProperties();
                    if (properties.Width() > 0 && properties.Height() > 0)
                    {
                        media_dimensions_ = std::to_wstring(properties.Width())
                            + L"x" + std::to_wstring(properties.Height());
                    }
                    const auto attributes = properties.Properties();
                    const auto attribute = [&](const GUID& key) {
                        return attributes.HasKey(key)
                            ? unbox_value_or<std::uint32_t>(attributes.Lookup(key), 0U) : 0U;
                    };
                    const auto primaries = attribute(MF_MT_VIDEO_PRIMARIES);
                    if (primaries == MFVideoPrimaries_BT709) media_color_info_ = L"BT.709";
                    else if (primaries == MFVideoPrimaries_BT2020) media_color_info_ = L"BT.2020";
                    const auto transfer = attribute(MF_MT_TRANSFER_FUNCTION);
                    std::wstring transfer_name;
                    if (transfer == MFVideoTransFunc_2084) transfer_name = L"HDR PQ";
                    else if (transfer == MFVideoTransFunc_HLG) transfer_name = L"HDR HLG";
                    else if (transfer == MFVideoTransFunc_sRGB) transfer_name = L"sRGB";
                    if (!transfer_name.empty())
                    {
                        if (!media_color_info_.empty()) media_color_info_ += L" · ";
                        media_color_info_ += transfer_name;
                    }
                    append(format_media_frame_rate(properties.FrameRate()));
                    if (!software_media_source_)
                    {
                        append(format_media_subtype(properties.Subtype()));
                        append(format_media_bitrate(properties.Bitrate()));
                    }
                }
            }

            media_playback_info_.clear();
            for (const auto& field : fields)
            {
                media_playback_info_ +=
                    media_playback_info_.empty() ? field : L" · " + field;
            }
            update_media_footer();
        }
        catch (const hresult_error&)
        {
            media_playback_info_.clear();
            update_media_footer();
        }
    }

    void MainWindow::update_footer_metadata()
    {
        if (current_index_ >= files_.size())
        {
            FooterMetadataText().Text(L"");
            return;
        }

        const auto& file = files_[current_index_];
        std::vector<std::wstring> fields;
        const auto append = [&fields](std::wstring value) {
            if (!value.empty())
            {
                fields.push_back(std::move(value));
            }
        };
        for (const auto field : footer_preferences_.order)
        {
            if (!glance::app::footer_field_enabled(footer_preferences_, field))
            {
                continue;
            }
            switch (field)
            {
            case glance::app::FooterField::size:
                append(formatted_size(file.size));
                break;
            case glance::app::FooterField::modified_time:
                if (file.last_write_time != 0)
                {
                    append(glance::app::localize_format(
                        L"FooterModifiedTimeFormat",
                        { formatted_time(file.last_write_time) }));
                }
                break;
            case glance::app::FooterField::creation_time:
                if (file.creation_time != 0)
                {
                    append(glance::app::localize_format(
                        L"FooterCreationTimeFormat",
                        { formatted_time(file.creation_time) }));
                }
                break;
            case glance::app::FooterField::taken_time:
                if (current_kind_ == glance::app::PreviewKind::image &&
                    !image_taken_time_.empty())
                {
                    append(glance::app::localize_format(
                        L"FooterTakenTimeFormat",
                        { image_taken_time_ }));
                }
                break;
            case glance::app::FooterField::permissions:
                append(footer_access_loaded_ ? footer_access_mode_ : L"--");
                break;
            case glance::app::FooterField::capture_parameters:
                if (current_kind_ == glance::app::PreviewKind::image)
                {
                    auto capture = image_capture_device_;
                    if (!image_capture_parameters_.empty())
                    {
                        if (!capture.empty()) capture += L" · ";
                        capture += image_capture_parameters_;
                    }
                    append(std::move(capture));
                }
                break;
            case glance::app::FooterField::line_endings:
                if (current_kind_ == glance::app::PreviewKind::text ||
                    current_kind_ == glance::app::PreviewKind::markdown ||
                    current_kind_ == glance::app::PreviewKind::web) append(text_line_endings_);
                break;
            case glance::app::FooterField::media_info:
            {
                std::wstring media_info;
                const auto append_media_info = [&media_info](std::wstring_view value) {
                    if (!value.empty())
                    {
                        if (!media_info.empty())
                        {
                            media_info += L" · ";
                        }
                        media_info.append(value);
                    }
                };
                if (current_kind_ == glance::app::PreviewKind::image)
                {
                    if (image_pixel_width_ > 0 && image_pixel_height_ > 0)
                    {
                        append_media_info(
                            std::to_wstring(image_pixel_width_) + L"x" +
                            std::to_wstring(image_pixel_height_));
                    }
                    if (image_bits_per_pixel_ > 0)
                    {
                        append_media_info(std::to_wstring(image_bits_per_pixel_) + L"bpp");
                    }
                    append_media_info(image_color_info_);
                }
                else if (current_kind_ == glance::app::PreviewKind::media)
                {
                    append_media_info(media_dimensions_);
                    append_media_info(media_playback_info_);
                    append_media_info(media_color_info_);
                }
                append(std::move(media_info));
                break;
            }
            }
        }

        std::wstring metadata;
        for (const auto& field : fields)
        {
            metadata += metadata.empty() ? field : L"  |  " + field;
        }
        FooterMetadataText().Text(metadata);
    }

    void MainWindow::update_generic_file_metadata()
    {
        if (current_kind_ != glance::app::PreviewKind::generic || current_index_ >= files_.size())
        {
            return;
        }
        const auto& file = files_[current_index_];
        std::wstring metadata = formatted_size(file.size);
        if (file.last_write_time != 0)
        {
            metadata += L"  |  " + glance::app::localize_format(
                L"GenericModifiedAt",
                { formatted_time(file.last_write_time) });
        }
        if (file.creation_time != 0)
        {
            metadata += L"  |  " + glance::app::localize_format(
                L"GenericCreatedAt",
                { formatted_time(file.creation_time) });
        }
        FileMetadataText().Text(metadata);
    }

    void MainWindow::request_footer_access_if_needed()
    {
        if (!glance::app::footer_field_enabled(
                footer_preferences_, glance::app::FooterField::permissions) ||
            footer_access_loaded_ || footer_access_requested_ ||
            current_index_ >= files_.size())
        {
            return;
        }

        const auto& file = files_[current_index_];
        if (!file.is_filesystem || file.path.empty() || file.is_cloud_placeholder)
        {
            footer_access_mode_ = L"--";
            footer_access_loaded_ = true;
            update_footer_metadata();
            return;
        }
        footer_access_requested_ = true;
        load_footer_access_async(file.path, content_generation_);
    }

    fire_and_forget MainWindow::load_pdf_async(
        std::wstring path,
        std::uint64_t generation,
        std::wstring password)
    {
        const auto lifetime = get_strong();
        const auto dispatcher = DispatcherQueue();
        cancel_pdf_render();
        auto session = pdf_render_client_;
        if (session == nullptr)
        {
            session = glance::app::acquire_paged_document_render_client();
            pdf_render_client_ = session;
        }
        if (session == nullptr)
        {
            show_provider_error(
                glance::app::localize(L"PdfComponentMissingError"),
                generation);
            co_return;
        }
        pdf_source_path_ = path;
        pdf_password_ = password;
        PdfLoadingText().Visibility(Visibility::Visible);
        const auto document_generation = session->begin_document();
        pdf_document_generation_ = document_generation;
        co_await resume_background();
        auto result = session->open(path, password, document_generation);
        static_cast<void>(dispatcher.TryEnqueue([
            lifetime,
            session,
            result = std::move(result),
            path = std::move(path),
            password = std::move(password),
            generation]() mutable {
            lifetime->apply_pdf_open_result(
                std::move(session),
                std::move(result),
                std::move(path),
                std::move(password),
                generation);
        }));
    }

    void MainWindow::apply_pdf_open_result(
        std::shared_ptr<glance::app::PagedDocumentRenderClient> session,
        glance::app::PagedDocumentOpenResult result,
        std::wstring path,
        std::wstring password,
        std::uint64_t generation)
    {
        using glance::contracts::document::Status;
        glance::contracts::log_event(
            L"PDF open completed: status=" +
            std::to_wstring(static_cast<std::uint32_t>(result.status)) +
            L", pages=" + std::to_wstring(result.page_count));
        if (generation != content_generation_ || session != pdf_render_client_)
        {
            return;
        }
        if (result.status == Status::password_required || result.status == Status::invalid_password)
        {
            PdfLoadingOverlay().Visibility(Visibility::Collapsed);
            pdf_source_path_ = std::move(path);
            pdf_password_ = std::move(password);
            reveal_deferred_preview();
            show_password_prompt(
                PasswordPromptTarget::pdf,
                result.status == Status::invalid_password);
            return;
        }
        if (result.status != Status::success)
        {
            show_provider_error(
                result.status == Status::dependency_missing
                    ? glance::app::localize(L"PdfComponentMissingError")
                    : glance::app::localize(L"PdfOpenError"),
                generation);
            return;
        }
        if (result.page_count == 0)
        {
            show_provider_error(glance::app::localize(L"PdfEmptyError"), generation);
            return;
        }
        hide_password_prompt();
        pdf_page_count_ = result.page_count;
        pdf_outline_ = std::move(result.outline);
        pdf_page_index_ = 0;
        render_pdf_page_async(pdf_page_index_, generation);
        build_pdf_navigation(generation);
    }

    fire_and_forget MainWindow::render_pdf_page_async(
        std::uint32_t page_index,
        std::uint64_t generation,
        bool dynamic_update)
    {
        const auto lifetime = get_strong();
        const auto dispatcher = DispatcherQueue();
        const auto session = pdf_render_client_;
        const auto request = pdf_render_request_.fetch_add(1, std::memory_order_relaxed) + 1;
        if (pdf_page_render_cancellation_) pdf_page_render_cancellation_->store(true);
        const auto cancellation = std::make_shared<std::atomic_bool>(false);
        pdf_page_render_cancellation_ = cancellation;
        if (session == nullptr || page_index >= pdf_page_count_)
        {
            co_return;
        }
        if (PdfPageImage().Source() != nullptr)
        {
            PdfLoadingText().Visibility(Visibility::Collapsed);
        }
        PdfLoadingOverlay().Visibility(Visibility::Visible);
        const auto render_dimension =
            glance::app::normalize_pdf_preview_render_dimension(
                static_cast<std::uint32_t>(glance::app::component_setting_value(
                    L"pdf",
                    L"render-dimension",
                    glance::app::default_pdf_preview_render_dimension)));
        AtomicCounterGuard foreground_render(pdf_foreground_render_requests_);
        const auto document_generation = pdf_document_generation_;
        co_await resume_background();
        if (request != pdf_render_request_.load(std::memory_order_relaxed))
        {
            co_return;
        }
        auto rendered = session->render_cached(
            page_index,
            render_dimension,
            document_generation,
            *cancellation);
        static_cast<void>(dispatcher.TryEnqueue([
            lifetime,
            session,
            rendered = std::move(rendered),
            page_index,
            request,
            generation,
            render_dimension,
            cancellation,
            dynamic_update]() mutable {
            using glance::contracts::document::Status;
            if (cancellation->load() || generation != lifetime->content_generation_ ||
                session != lifetime->pdf_render_client_ ||
                page_index != lifetime->pdf_page_index_ ||
                request != lifetime->pdf_render_request_.load(std::memory_order_relaxed))
            {
                return;
            }
            if (!rendered || rendered->status != Status::success)
            {
                lifetime->show_provider_error(
                    glance::app::localize(L"PdfRenderError"),
                    generation);
                return;
            }
            try
            {
                lifetime->PdfPageImage().Source(create_pdf_bitmap(*rendered));
                lifetime->PdfLoadingOverlay().Visibility(Visibility::Collapsed);
                lifetime->PdfPageText().Text(
                    std::to_wstring(page_index + 1) + L" / " +
                    std::to_wstring(lifetime->pdf_page_count_));
                lifetime->sync_pdf_thumbnail_selection();
                lifetime->auto_fit_window_to_content(
                    rendered->page_width_points,
                    rendered->page_height_points,
                    dynamic_update);
                lifetime->preload_pdf_pages_async(page_index, render_dimension, cancellation);
                if (!dynamic_update)
                {
                    const auto weak = lifetime->get_weak();
                    static_cast<void>(lifetime->DispatcherQueue().TryEnqueue(
                        Microsoft::UI::Dispatching::DispatcherQueuePriority::Low,
                        [weak, generation] {
                            const auto self = weak.get();
                            if (self == nullptr ||
                                generation != self->content_generation_ ||
                                self->current_kind_ != glance::app::PreviewKind::document)
                            {
                                return;
                            }
                            const auto scroller = self->PdfScroller();
                            scroller.CancelDirectManipulations();
                            scroller.ReleasePointerCaptures();
                            self->pdf_panning_ = false;
                            scroller.UpdateLayout();
                            const bool accepted =
                                scroller.ChangeView(0.0, 0.0, 1.0F, true);
                            glance::contracts::log_event(
                                L"PDF view reset after layout: accepted=" +
                                std::to_wstring(accepted) +
                                L", zoom=" +
                                std::to_wstring(scroller.ZoomFactor()));
                        }));
                }
            }
            catch (const hresult_error& error)
            {
                lifetime->show_provider_error(
                    glance::app::localize_format(L"PdfRenderErrorDetail", { error.message() }),
                    generation);
            }
        }));
    }

    fire_and_forget MainWindow::preload_pdf_pages_async(
        std::uint32_t page, std::uint32_t dimension,
        std::shared_ptr<std::atomic_bool> cancellation)
    {
        const auto lifetime = get_strong();
        const auto session = pdf_render_client_;
        const auto document_generation = pdf_document_generation_;
        const auto count = pdf_page_count_;
        // Avoid speculative bitmaps larger than the entire cache budget.
        if (!session || static_cast<std::uint64_t>(dimension) * dimension * 4 > 192ULL * 1024 * 1024)
            co_return;
        try
        {
            co_await resume_after(std::chrono::milliseconds(100));
            co_await resume_background();
            for (const auto neighbor : { page + 1, page == 0 ? count : page - 1 })
            {
                if (cancellation->load()) co_return;
                if (neighbor >= count) continue;
                AtomicCounterGuard foreground_render(pdf_foreground_render_requests_);
                static_cast<void>(session->render_cached(
                    neighbor, dimension, document_generation, *cancellation));
            }
        }
        catch (...)
        {
            // Speculative work must not interrupt the visible document.
        }
    }

    fire_and_forget MainWindow::load_pdf_thumbnail_async(
        std::uint32_t page, std::uint64_t generation,
        winrt::weak_ref<Image> image, std::shared_ptr<std::atomic_bool> cancellation)
    {
        const auto lifetime = get_strong();
        const auto dispatcher = DispatcherQueue();
        const auto session = pdf_render_client_;
        const auto document_generation = pdf_document_generation_;
        bool acquired{};
        try
        {
            co_await resume_background();
            while (!cancellation->load())
            {
                if (pdf_foreground_render_requests_.load() == 0 &&
                    !pdf_thumbnail_busy_.test_and_set())
                {
                    acquired = true;
                    break;
                }
                co_await resume_after(std::chrono::milliseconds(16));
            }
            if (!acquired) co_return;
            auto rendered = session->render(page, 176, 132, document_generation);
            pdf_thumbnail_busy_.clear();
            acquired = false;
            if (rendered.status != glance::contracts::document::Status::success)
            {
                co_return;
            }
            if (!dispatcher.TryEnqueue([
                    lifetime,
                    session,
                    rendered = std::move(rendered),
                    image,
                    cancellation,
                    generation]() mutable {
                    if (generation != lifetime->content_generation_ ||
                        session != lifetime->pdf_render_client_ ||
                        cancellation->load())
                    {
                        return;
                    }
                    try
                    {
                        if (auto target = image.get())
                        {
                            target.Source(create_pdf_bitmap(rendered));
                        }
                    }
                    catch (...)
                    {
                    }
                }))
            {
                co_return;
            }
        }
        catch (...)
        {
            if (acquired) pdf_thumbnail_busy_.clear();
        }
    }

    fire_and_forget MainWindow::load_directory_async(std::wstring path, std::uint64_t generation)
    {
        const auto lifetime = get_strong();
        const auto dispatcher = DispatcherQueue();
        co_await resume_background();
        auto preview = glance::app::load_directory_preview(path);
        static_cast<void>(dispatcher.TryEnqueue(
            [lifetime, preview = std::move(preview), generation]() mutable {
                lifetime->apply_archive_preview(std::move(preview), generation);
            }));
    }

    void MainWindow::apply_archive_preview(
        glance::app::ArchivePreview preview,
        std::uint64_t generation)
    {
        if (generation != content_generation_)
        {
            return;
        }
        cancel_archive_icon_load();
        if (!preview.error.empty())
        {
            show_provider_error(std::move(preview.error), generation);
            return;
        }

        archive_entry_compressed_size_available_ =
            !archive_preview_is_directory_ && preview.entry_compressed_size_available;
        update_archive_header_state();
        auto root_nodes = ArchiveEntryTree().RootNodes();
        root_nodes.Clear();
        FolderEntryList().Items().Clear();
        if (archive_preview_is_directory_)
        {
            sort_folder_entries(preview.entries, folder_preview_preferences_);
        }
        auto state = std::make_shared<ArchiveRenderState>();
        state->preview = std::move(preview);
        state->generation = generation;
        state->icon_targets.reserve(state->preview.entry_count);
        state->icon_controls.reserve(state->preview.entry_count);
        for (const auto& entry : state->preview.entries)
        {
            state->pending.push_back(PendingArchiveNode{ &entry, nullptr });
        }
        if (!archive_preview_is_directory_ &&
            !active_file_directory_descriptor_.info_fields.empty())
        {
            const auto format_value = [this](
                                          const glance::app::FileDirectoryValue& value) {
                using glance::contracts::components::FileDirectoryValueKind;
                switch (value.kind)
                {
                case FileDirectoryValueKind::text:
                    return value.text;
                case FileDirectoryValueKind::unsigned_integer:
                    return std::to_wstring(value.unsigned_value);
                case FileDirectoryValueKind::bytes:
                    return formatted_size(value.unsigned_value);
                case FileDirectoryValueKind::timestamp:
                    return formatted_time(value.unsigned_value);
                case FileDirectoryValueKind::ratio:
                {
                    std::wostringstream text;
                    text << std::fixed << std::setprecision(1)
                         << value.ratio_value * 100.0 << L'%';
                    return text.str();
                }
                default:
                    return std::wstring(L"--");
                }
            };
            for (const auto& field : active_file_directory_descriptor_.info_fields)
            {
                if (!state->status.empty())
                {
                    state->status += L"  |  ";
                }
                state->status += field.label + L" " + format_value(field.value);
            }
        }
        else
        {
            state->status = glance::app::localize_format(
                L"FileCount",
                { std::to_wstring(state->preview.file_count) });
        }
        if (archive_preview_is_directory_)
        {
            state->status += L"  |  " + glance::app::localize_format(
                state->preview.truncated ? L"PartialTotalSize" : L"TotalSize",
                { state->preview.original_size_known
                    ? formatted_size(state->preview.original_size)
                    : std::wstring(L"--") });
        }
        else if (active_file_directory_descriptor_.info_fields.empty())
        {
            const auto compressed_size = state->preview.compressed_size_known
                ? formatted_size(state->preview.compressed_size)
                : std::wstring(L"--");
            const auto original_size = state->preview.original_size_known
                ? formatted_size(state->preview.original_size)
                : std::wstring(L"--");
            std::wstring compression_ratio{ L"--" };
            if (state->preview.compressed_size_known &&
                state->preview.original_size_known &&
                state->preview.original_size != 0)
            {
                std::wostringstream value;
                value << std::fixed << std::setprecision(1)
                      << static_cast<double>(state->preview.compressed_size) * 100.0 /
                             static_cast<double>(state->preview.original_size)
                      << L'%';
                compression_ratio = value.str();
            }
            state->status += L"  |  " + glance::app::localize_format(
                L"ArchiveCompressedSize",
                { compressed_size });
            state->status += L"  |  " + glance::app::localize_format(
                L"ArchiveOriginalSize",
                { original_size });
            state->status += L"  |  " + glance::app::localize_format(
                L"ArchiveCompressionRatio",
                { compression_ratio });
        }
        if (state->preview.truncated)
        {
            state->status += L"  |  " + glance::app::localize(L"ListTruncated");
        }
        if (state->preview.depth_limited)
        {
            state->status += L"  |  " + glance::app::localize(L"ArchiveDepthLimited");
        }
        if (archive_preview_is_directory_)
        {
            state->status += L"  |  " + glance::app::localize(L"FolderNavigationHint");
        }
        archive_render_state_ = state;
        render_archive_batch(state);
    }

    void MainWindow::render_archive_batch(const std::shared_ptr<ArchiveRenderState>& state)
    {
        if (state->generation != content_generation_ ||
            archive_render_state_ != state ||
            current_kind_ != glance::app::PreviewKind::archive)
        {
            return;
        }

        constexpr std::size_t batch_size = 64;
        auto root_nodes = ArchiveEntryTree().RootNodes();
        auto folder_items = FolderEntryList().Items();
        for (std::size_t index = 0; index < batch_size && !state->pending.empty(); ++index)
        {
            const auto pending = std::move(state->pending.front());
            state->pending.pop_front();
            const auto& entry = *pending.entry;

            Grid row;
            std::vector<ArchiveColumnSpec> component_columns;
            std::span<const ArchiveColumnSpec> columns;
            if (!archive_preview_is_directory_ &&
                !active_file_directory_columns_.empty())
            {
                component_columns.reserve(active_file_directory_columns_.size());
                for (std::size_t column = 0;
                     column < active_file_directory_columns_.size();
                     ++column)
                {
                    const auto descriptor_index =
                        active_file_directory_columns_[column];
                    const auto& descriptor =
                        active_file_directory_descriptor_.columns[descriptor_index];
                    component_columns.push_back(ArchiveColumnSpec{
                        .kind = ArchiveColumnKind::name,
                        .width = column == 0
                            ? 0.0
                            : static_cast<double>(
                                descriptor.width == 0 ? 110 : descriptor.width) });
                }
                columns = component_columns;
            }
            else
            {
                columns = archive_columns(
                    archive_preview_is_directory_,
                    archive_entry_compressed_size_available_);
            }
            configure_archive_columns(row, columns);

            Grid name_cell;
            name_cell.Margin(Thickness{ 8, 0, 8, 0 });
            ColumnDefinition icon_column;
            icon_column.Width(GridLength{ 28, GridUnitType::Pixel });
            name_cell.ColumnDefinitions().Append(icon_column);
            ColumnDefinition name_text_column;
            name_text_column.Width(GridLength{ 1, GridUnitType::Star });
            name_cell.ColumnDefinitions().Append(name_text_column);

            Grid icon_host;
            icon_host.Width(20);
            icon_host.Height(20);
            icon_host.HorizontalAlignment(HorizontalAlignment::Left);
            icon_host.VerticalAlignment(VerticalAlignment::Center);
            Grid::SetColumn(icon_host, 0);

            const std::uint32_t icon_pixel_size =
                archive_preview_is_directory_ ? folder_icon_pixel_size : 16;
            Image icon_image;
            icon_image.Width(icon_pixel_size);
            icon_image.Height(icon_pixel_size);
            icon_image.Stretch(Media::Stretch::Uniform);
            icon_image.Visibility(Visibility::Collapsed);
            icon_host.Children().Append(icon_image);

            FontIcon fallback_icon;
            fallback_icon.FontSize(13);
            fallback_icon.Glyph(entry.is_folder ? L"\xE8B7" : L"\xE8A5");
            icon_host.Children().Append(fallback_icon);
            name_cell.Children().Append(icon_host);

            TextBlock name_text;
            name_text.Text(entry.name);
            name_text.FontSize(12);
            name_text.VerticalAlignment(VerticalAlignment::Center);
            name_text.TextTrimming(TextTrimming::CharacterEllipsis);
            Grid::SetColumn(name_text, 1);
            name_cell.Children().Append(name_text);
            Grid::SetColumn(name_cell, 0);
            row.Children().Append(name_cell);

            const auto icon_path = entry.path.empty() ? entry.name : entry.path;
            auto extension = entry.is_folder
                ? std::wstring(L":folder")
                : std::filesystem::path(icon_path).extension().wstring();
            std::ranges::transform(extension, extension.begin(), [](wchar_t value) {
                return static_cast<wchar_t>(std::towlower(value));
            });
            if (extension.empty())
            {
                extension = L":file";
            }
            const auto control_index = state->icon_controls.size();
            state->icon_controls.push_back(ArchiveIconControl{
                icon_image,
                fallback_icon });
            state->icon_targets.push_back(ArchiveIconTarget{
                icon_path,
                std::move(extension),
                control_index,
                icon_pixel_size,
                entry.is_folder,
                archive_preview_is_directory_ &&
                    !entry.is_folder &&
                    (entry.attributes &
                        (FILE_ATTRIBUTE_OFFLINE |
                         FILE_ATTRIBUTE_RECALL_ON_DATA_ACCESS |
                         FILE_ATTRIBUTE_RECALL_ON_OPEN)) == 0 });

            const auto append_text = [&row](std::wstring_view value, int column, TextAlignment alignment = TextAlignment::Left) {
                TextBlock text;
                text.Text(value);
                text.FontSize(12);
                text.VerticalAlignment(VerticalAlignment::Center);
                text.TextAlignment(alignment);
                text.TextTrimming(TextTrimming::CharacterEllipsis);
                text.Margin(Thickness{ 8, 0, 8, 0 });
                Grid::SetColumn(text, column);
                row.Children().Append(text);
            };
            for (std::size_t column = 1; column < columns.size(); ++column)
            {
                if (!active_file_directory_columns_.empty())
                {
                    const auto descriptor_index =
                        active_file_directory_columns_[column];
                    if (descriptor_index >= entry.values.size())
                    {
                        continue;
                    }
                    const auto& descriptor =
                        active_file_directory_descriptor_.columns[descriptor_index];
                    const auto& value = entry.values[descriptor_index];
                    std::wstring text;
                    const auto kind = static_cast<
                        glance::contracts::components::FileDirectoryValueKind>(value.kind);
                    switch (kind)
                    {
                    case glance::contracts::components::FileDirectoryValueKind::text:
                        text = value.text;
                        break;
                    case glance::contracts::components::FileDirectoryValueKind::bytes:
                        if (!entry.is_folder)
                        {
                            text = formatted_size(value.unsigned_value);
                        }
                        break;
                    case glance::contracts::components::FileDirectoryValueKind::timestamp:
                        if (value.unsigned_value != 0)
                        {
                            text = formatted_time(value.unsigned_value);
                        }
                        break;
                    case glance::contracts::components::FileDirectoryValueKind::unsigned_integer:
                        text = std::to_wstring(value.unsigned_value);
                        break;
                    case glance::contracts::components::FileDirectoryValueKind::ratio:
                    {
                        std::wostringstream output;
                        output << std::fixed << std::setprecision(1)
                               << value.ratio_value * 100.0 << L'%';
                        text = output.str();
                        break;
                    }
                    case glance::contracts::components::FileDirectoryValueKind::none:
                    default:
                        break;
                    }
                    append_text(
                        text,
                        static_cast<int>(column),
                        descriptor.alignment ==
                                glance::contracts::components::FileDirectoryAlignment::right
                            ? TextAlignment::Right
                            : TextAlignment::Left);
                    continue;
                }
                switch (columns[column].kind)
                {
                case ArchiveColumnKind::type:
                    append_text(entry.type_name, static_cast<int>(column));
                    break;
                case ArchiveColumnKind::modified_time:
                    append_text(
                        entry.modified_time == 0 ? L"" : formatted_time(entry.modified_time),
                        static_cast<int>(column));
                    break;
                case ArchiveColumnKind::compressed_size:
                    append_text(
                        entry.is_folder
                            ? L""
                            : entry.compressed_size_known
                                ? formatted_size(entry.compressed_size)
                                : L"--",
                        static_cast<int>(column),
                        TextAlignment::Right);
                    break;
                case ArchiveColumnKind::original_size:
                    append_text(
                        entry.is_folder
                            ? L""
                            : entry.original_size_known
                                ? formatted_size(entry.original_size)
                                : L"--",
                        static_cast<int>(column),
                        TextAlignment::Right);
                    break;
                case ArchiveColumnKind::name:
                default:
                    break;
                }
            }

            if (archive_preview_is_directory_)
            {
                ListViewItem item;
                item.Content(row);
                ToolTipService::SetToolTip(item, box_value(entry.name));
                folder_items.Append(item);
                if (!pending_folder_selection_path_.empty() &&
                    CompareStringOrdinal(entry.path.c_str(), -1,
                        pending_folder_selection_path_.c_str(), -1, TRUE) == CSTR_EQUAL)
                {
                    FolderEntryList().SelectedIndex(static_cast<int>(folder_items.Size() - 1));
                    if (!pending_folder_scroll_offset_valid_) FolderEntryList().ScrollIntoView(item);
                    pending_folder_selection_path_.clear();
                }
            }
            else
            {
                TreeViewNode node;
                node.Content(row);
                if (pending.parent != nullptr)
                {
                    pending.parent.Children().Append(node);
                }
                else
                {
                    root_nodes.Append(node);
                }
                for (const auto& child : entry.children)
                {
                    state->pending.push_back(PendingArchiveNode{ &child, node });
                }
            }
        }

        if (!state->pending.empty())
        {
            const auto lifetime = get_strong();
            static_cast<void>(DispatcherQueue().TryEnqueue([lifetime, state] {
                lifetime->render_archive_batch(state);
            }));
            return;
        }

        ArchiveStatusText().Text(state->status);
        pending_folder_selection_path_.clear();
        if (archive_preview_is_directory_ && pending_folder_scroll_offset_valid_)
        {
            FolderEntryList().UpdateLayout();
            if (const auto scroller = find_scroll_viewer(FolderEntryList()))
            {
                static_cast<void>(scroller.ChangeView(
                    nullptr,
                    pending_folder_scroll_offset_,
                    nullptr,
                    true));
            }
            pending_folder_scroll_offset_valid_ = false;
        }
        if (!state->icon_targets.empty())
        {
            auto cancellation = std::make_shared<std::atomic_bool>(false);
            archive_icon_cancellation_ = cancellation;
            load_archive_icons_async(
                std::move(state->icon_targets),
                state->generation,
                std::move(cancellation));
        }
    }

    void MainWindow::cancel_archive_icon_load() noexcept
    {
        if (archive_icon_cancellation_ != nullptr)
        {
            archive_icon_cancellation_->store(true, std::memory_order_release);
            archive_icon_cancellation_.reset();
        }
    }

    fire_and_forget MainWindow::load_archive_icons_async(
        std::vector<ArchiveIconTarget> targets,
        std::uint64_t generation,
        std::shared_ptr<std::atomic_bool> cancellation)
    {
        const auto lifetime = get_strong();
        const auto dispatcher = DispatcherQueue();
        co_await resume_background();

        std::vector<ArchiveIconTarget> thumbnail_targets;
        std::unordered_map<std::wstring, std::vector<ArchiveIconTarget>> groups;
        for (auto& target : targets)
        {
            if (target.thumbnail_candidate)
            {
                thumbnail_targets.push_back(target);
            }
            groups[target.cache_key].push_back(std::move(target));
        }
        for (auto& [cache_key, group] : groups)
        {
            if (cancellation->load(std::memory_order_acquire))
            {
                co_return;
            }
            static_cast<void>(cache_key);
            const auto& representative = group.front();
            auto bitmap = glance::app::load_shell_icon(
                representative.path,
                representative.is_folder,
                representative.pixel_size,
                true);
            if (bitmap == nullptr)
            {
                continue;
            }

            auto targets_for_ui = group;
            static_cast<void>(dispatcher.TryEnqueue(
                [lifetime,
                 cancellation,
                 bitmap = std::move(bitmap),
                 group = std::move(targets_for_ui),
                 generation]() mutable {
                    if (cancellation->load(std::memory_order_acquire) ||
                        generation != lifetime->content_generation_ ||
                        lifetime->current_kind_ != glance::app::PreviewKind::archive)
                    {
                        return;
                    }
                    try
                    {
                        const auto state = lifetime->archive_render_state_;
                        if (state == nullptr || state->generation != generation)
                        {
                            return;
                        }
                        const auto source = glance::app::create_shell_icon_source(*bitmap);
                        if (source == nullptr)
                        {
                            return;
                        }
                        for (auto& target : group)
                        {
                            if (target.control_index >= state->icon_controls.size())
                            {
                                continue;
                            }
                            const auto& controls =
                                state->icon_controls[target.control_index];
                            controls.image.Source(source);
                            controls.image.Visibility(Visibility::Visible);
                            controls.fallback.Visibility(Visibility::Collapsed);
                        }
                    }
                    catch (...)
                    {
                    }
                }));
        }

        struct ThumbnailUpdate
        {
            ArchiveIconTarget target;
            glance::app::ShellIconBitmapPtr bitmap;
        };
        std::vector<ThumbnailUpdate> updates;
        updates.reserve(thumbnail_update_batch_size);
        const auto dispatch_updates = [&]() {
            if (updates.empty())
            {
                return;
            }
            auto pending = std::move(updates);
            updates.clear();
            updates.reserve(thumbnail_update_batch_size);
            static_cast<void>(dispatcher.TryEnqueue(
                [lifetime,
                 cancellation,
                 pending = std::move(pending),
                 generation]() mutable {
                    if (generation != lifetime->content_generation_ ||
                        cancellation->load(std::memory_order_acquire) ||
                        lifetime->current_kind_ != glance::app::PreviewKind::archive ||
                        !lifetime->archive_preview_is_directory_)
                    {
                        return;
                    }
                    const auto state = lifetime->archive_render_state_;
                    if (state == nullptr || state->generation != generation)
                    {
                        return;
                    }
                    for (auto& update : pending)
                    {
                        try
                        {
                            if (update.target.control_index >=
                                state->icon_controls.size())
                            {
                                continue;
                            }
                            const auto source =
                                glance::app::create_shell_icon_source(*update.bitmap);
                            if (source == nullptr)
                            {
                                continue;
                            }
                            const auto& controls =
                                state->icon_controls[update.target.control_index];
                            controls.image.Source(source);
                            controls.image.Visibility(Visibility::Visible);
                            controls.fallback.Visibility(Visibility::Collapsed);
                        }
                        catch (...)
                        {
                        }
                    }
                }));
        };

        for (auto& target : thumbnail_targets)
        {
            if (cancellation->load(std::memory_order_acquire))
            {
                co_return;
            }
            auto bitmap = glance::app::load_shell_thumbnail(
                target.path,
                folder_thumbnail_pixel_size);
            if (cancellation->load(std::memory_order_acquire))
            {
                co_return;
            }
            if (bitmap == nullptr)
            {
                continue;
            }
            updates.push_back(ThumbnailUpdate{
                std::move(target),
                std::move(bitmap) });
            if (updates.size() >= thumbnail_update_batch_size)
            {
                dispatch_updates();
            }
        }
        dispatch_updates();
    }

    fire_and_forget MainWindow::load_component_async(
        std::wstring path,
        std::uint64_t generation)
    {
        const auto weak = get_weak();
        const auto dispatcher = DispatcherQueue();
        const auto language = glance::app::current_ui_language();
        const auto color_scheme =
            RootGrid().ActualTheme() == ElementTheme::Dark
            ? glance::contracts::components::PreviewColorScheme::dark
            : glance::contracts::components::PreviewColorScheme::light;
        glance::contracts::components::PreviewPreparationOptions options;
        wcscpy_s(options.effective_extension, effective_extension_.c_str());
        const auto raster_scale = RootGrid().XamlRoot() != nullptr
            ? RootGrid().XamlRoot().RasterizationScale() : 1.0;
        options.maximum_dimension = static_cast<std::uint32_t>(std::clamp(
            std::max(RootGrid().ActualWidth(), RootGrid().ActualHeight()) * raster_scale,
            1024.0, 8192.0));
        const auto cancellation = std::make_shared<std::atomic_bool>(false);
        component_preparation_cancellation_ = cancellation;
        co_await resume_background();

        auto result = glance::app::prepare_component_preview(
            path,
            language,
            options,
            color_scheme,
            [weak, dispatcher, generation, language](std::wstring text) mutable {
                static_cast<void>(dispatcher.TryEnqueue([
                    weak,
                    text = std::move(text),
                    generation,
                    language]() mutable {
                    const auto lifetime = weak.get();
                    if (lifetime == nullptr ||
                        generation != lifetime->content_generation_ ||
                        lifetime->current_kind_ != glance::app::PreviewKind::component ||
                        language != glance::app::current_ui_language())
                    {
                        return;
                    }
                    lifetime->component_loading_language_ = language;
                    lifetime->ComponentLoadingText().Text(
                        text.empty()
                            ? glance::app::localize(L"Loading")
                            : std::move(text));
                    lifetime->ComponentLoadingText().Visibility(Visibility::Visible);
                }));
            }, cancellation);

        static_cast<void>(dispatcher.TryEnqueue([
            weak,
            result = std::move(result),
            generation]() mutable {
            const auto lifetime = weak.get();
            if (lifetime == nullptr ||
                generation != lifetime->content_generation_ ||
                lifetime->current_kind_ != glance::app::PreviewKind::component)
            {
                return;
            }
            if (result.status !=
                    glance::contracts::components::PrepareStatus::success ||
                (result.output_path.empty() && result.file_directory == nullptr))
            {
                if (result.status !=
                    glance::contracts::components::PrepareStatus::cancelled)
                {
                    lifetime->show_provider_error(
                        result.error_detail.empty()
                            ? glance::app::localize(L"ComponentStateError")
                            : std::move(result.error_detail),
                        generation);
                }
                else
                {
                    lifetime->ComponentLoadingText().Visibility(Visibility::Collapsed);
                }
                return;
            }

            lifetime->apply_component_preview(std::move(result), generation);
        }));
    }

    fire_and_forget MainWindow::load_component_file_directory_async(
        std::shared_ptr<void> session,
        std::wstring password,
        std::uint64_t generation)
    {
        const auto weak = get_weak();
        const auto dispatcher = DispatcherQueue();
        const auto language = glance::app::current_ui_language();
        co_await resume_background();

        glance::app::FileDirectoryDescriptor descriptor;
        const auto status = glance::app::open_component_file_directory(
            session,
            language,
            password,
            descriptor);
        glance::app::ArchivePreview preview;
        if (status == glance::contracts::components::FileDirectoryOpenStatus::ready)
        {
            std::unordered_set<std::uint64_t> visited;
            if (!append_component_directory_tree(
                    session,
                    descriptor,
                    0,
                    1,
                    preview.entries,
                    preview,
                    visited))
            {
                preview.error = glance::app::localize(L"ArchiveReadError");
            }
            apply_component_directory_summary(descriptor, preview);
        }

        static_cast<void>(dispatcher.TryEnqueue([
            weak,
            session = std::move(session),
            descriptor = std::move(descriptor),
            preview = std::move(preview),
            status,
            generation]() mutable {
            const auto lifetime = weak.get();
            if (lifetime == nullptr || generation != lifetime->content_generation_ ||
                session != lifetime->active_component_file_directory_ ||
                lifetime->current_kind_ != glance::app::PreviewKind::archive)
            {
                return;
            }
            if (status ==
                    glance::contracts::components::FileDirectoryOpenStatus::password_required ||
                status ==
                    glance::contracts::components::FileDirectoryOpenStatus::invalid_password)
            {
                lifetime->show_password_prompt(
                    PasswordPromptTarget::archive,
                    status == glance::contracts::components::
                        FileDirectoryOpenStatus::invalid_password);
                return;
            }
            if (status != glance::contracts::components::FileDirectoryOpenStatus::ready)
            {
                if (status !=
                    glance::contracts::components::FileDirectoryOpenStatus::cancelled)
                {
                    lifetime->show_provider_error(
                        glance::app::localize(L"ArchiveReadError"),
                        generation);
                }
                return;
            }
            lifetime->active_file_directory_descriptor_ = std::move(descriptor);
            lifetime->archive_entry_compressed_size_available_ =
                preview.entry_compressed_size_available;
            lifetime->update_archive_header_state();
            lifetime->apply_archive_preview(std::move(preview), generation);
        }));
    }

    fire_and_forget MainWindow::refresh_component_loading_text_async(
        std::wstring path,
        std::uint64_t generation)
    {
        const auto weak = get_weak();
        const auto dispatcher = DispatcherQueue();
        const auto language = glance::app::current_ui_language();
        co_await resume_background();

        auto message = glance::app::component_loading_text(path, language);
        static_cast<void>(dispatcher.TryEnqueue([
            weak,
            message = std::move(message),
            generation,
            language]() mutable {
            const auto lifetime = weak.get();
            if (lifetime == nullptr ||
                generation != lifetime->content_generation_ ||
                lifetime->current_kind_ != glance::app::PreviewKind::component ||
                language != glance::app::current_ui_language())
            {
                return;
            }

            lifetime->component_loading_language_ = language;
            if (!message.component_found)
            {
                lifetime->ComponentLoadingText().Visibility(Visibility::Collapsed);
                return;
            }
            lifetime->ComponentLoadingText().Text(
                message.text.empty()
                    ? glance::app::localize(L"Loading")
                    : std::move(message.text));
            lifetime->ComponentLoadingText().Visibility(Visibility::Visible);
        }));
    }

    void MainWindow::restore_resolved_window_placement(std::uint64_t generation)
    {
        const bool restore = generation == placement_restore_generation_;
        placement_restore_generation_ = 0;
        if (!auto_fit_applies())
        {
            if (restore && !cli_explicit_geometry_ && !topmost_ && !user_sized_)
            {
                position_initial_window();
            }
            reveal_deferred_preview();
        }
    }

    void MainWindow::apply_component_preview(
        glance::app::ComponentPreviewResult result,
        std::uint64_t generation)
    {
        exclude_right_click_navigation_ = result.exclude_right_click_navigation;
        using glance::contracts::components::PreviewContentFormat;
        using glance::contracts::components::PreviewContentKind;

        glance::app::PreviewKind kind = glance::app::PreviewKind::generic;
        if (result.kind == PreviewContentKind::text &&
            result.format == PreviewContentFormat::plain_text)
        {
            kind = glance::app::PreviewKind::text;
        }
        else if (result.kind == PreviewContentKind::text &&
                 result.format == PreviewContentFormat::markdown)
        {
            kind = glance::app::PreviewKind::markdown;
        }
        else if (result.kind == PreviewContentKind::image &&
                 result.format == PreviewContentFormat::image_file)
        {
            kind = glance::app::PreviewKind::image;
        }
        else if (result.kind == PreviewContentKind::media &&
                 result.format == PreviewContentFormat::media_file)
        {
            kind = glance::app::PreviewKind::media;
        }
        else if (result.kind == PreviewContentKind::document &&
                 result.format == PreviewContentFormat::pdf)
        {
            kind = glance::app::PreviewKind::document;
        }
        else if (result.kind == PreviewContentKind::document &&
                 (result.format == PreviewContentFormat::native_surface ||
                  result.format == PreviewContentFormat::component_view))
        {
            kind = glance::app::PreviewKind::native_document;
        }
        else if (result.kind == PreviewContentKind::web &&
                 result.format == PreviewContentFormat::html)
        {
            kind = glance::app::PreviewKind::web;
        }
        else if (result.kind == PreviewContentKind::directory &&
                 result.format == PreviewContentFormat::file_directory &&
                 result.file_directory != nullptr)
        {
            kind = glance::app::PreviewKind::archive;
        }

        if (kind == glance::app::PreviewKind::generic ||
            generation != content_generation_ ||
            current_index_ >= files_.size())
        {
            show_provider_error(glance::app::localize(L"ComponentStateError"), generation);
            return;
        }
        if (kind == glance::app::PreviewKind::document &&
            !glance::app::paged_document_renderer().has_value())
        {
            present_generic(files_[current_index_]);
            return;
        }
        window_placement_identity_ = glance::app::WindowPlacementIdentity::component(result.component_id);
        const auto show_component_notice = [&] {
            if (result.notice.empty())
            {
                return;
            }
            show_preview_message(
                std::move(result.notice),
                result.notice_severity == glance::contracts::components::
                        PreviewNoticeSeverity::warning
                    ? InfoBarSeverity::Warning
                    : InfoBarSeverity::Informational,
                true,
                result.notice_duration_ms == 0
                    ? 2880
                    : result.notice_duration_ms);
        };
        if (kind == glance::app::PreviewKind::media &&
            result.native_media_renderer != nullptr)
        {
            active_native_media_component_id_ =
                result.native_media_renderer->component_id;
            active_component_preview_ = std::move(result.lease);
            content_preview_kind_ = kind;
            current_kind_ = kind;
            native_media_active_ = true;
            native_media_query_in_flight_ = false;
            native_media_dimensions_applied_ = false;
            native_media_state_ = {};
            update_preview_mode_button();
            show_content_panel(kind);

            media_is_audio_ = false;
            media_seek_wheel_delta_ = 0;
            media_volume_wheel_delta_ = 0;
            const auto preferences = glance::app::load_media_preview_preferences();
            MediaVolumeSlider().Value(preferences.video_volume_percent);
            reverse_media_seek_wheel_ = preferences.reverse_seek_wheel;
            MediaPreview().SetMediaPlayer(nullptr);
            MediaPreview().Visibility(Visibility::Collapsed);
            AudioMetadataPanel().Visibility(Visibility::Collapsed);
            MediaControlsOverlay().RequestedTheme(ElementTheme::Dark);
            MediaControlsOverlay().Background(
                Media::SolidColorBrush(Windows::UI::Color{ 153, 0, 0, 0 }));
            const auto white = Media::SolidColorBrush(
                Windows::UI::Color{ 255, 255, 255, 255 });
            MediaPlayPauseIcon().Foreground(white);
            MediaMuteIcon().Foreground(white);
            MediaTimeText().Foreground(white);
            media_dimensions_.clear();
            media_color_info_.clear();
            media_playback_info_.clear();
            media_playback_item_ = nullptr;
            media_playback_generation_ = 0;
            media_controls_idle_ticks_ = 0;
            show_media_controls();
            update_media_surface_background();
            ComponentLoadingText().Visibility(Visibility::Collapsed);

            auto surface = std::make_shared<glance::app::NativePreviewSurface>(
                window_,
                result.native_media_renderer->host_path,
                active_component_preview_,
                [weak = get_weak()] {
                    if (const auto self = weak.get())
                    {
                        static_cast<void>(self->handle_preview_content_double_click());
                    }
                },
                [weak = get_weak()](
                    WPARAM message,
                    const MSLLHOOKSTRUCT& input) -> bool {
                    const auto self = weak.get();
                    if (self == nullptr || !self->native_media_active_)
                    {
                        return false;
                    }
                    self->show_media_controls();
                    if ((message == WM_MBUTTONDOWN || message == WM_MBUTTONUP) &&
                        self->middle_click_gallery_enabled_)
                    {
                        if (message == WM_MBUTTONDOWN)
                        {
                            self->toggle_gallery_mode();
                        }
                        return true;
                    }
                    if (message != WM_MOUSEWHEEL)
                    {
                        return false;
                    }
                    const int delta = static_cast<short>(HIWORD(input.mouseData));
                    if (self->handle_gallery_wheel(delta))
                    {
                        return true;
                    }
                    if ((GetKeyState(VK_CONTROL) & 0x8000) == 0)
                    {
                        return false;
                    }
                    self->media_volume_wheel_delta_ += delta;
                    const int steps = self->media_volume_wheel_delta_ / WHEEL_DELTA;
                    self->media_volume_wheel_delta_ %= WHEEL_DELTA;
                    if (steps != 0)
                    {
                        const double volume = std::clamp(
                            self->MediaVolumeSlider().Value() + steps * 5.0,
                            0.0,
                            100.0);
                        self->MediaVolumeSlider().Value(volume);
                        self->native_media_state_.flags &=
                            ~glance::contracts::native_preview::media_state_muted;
                        if (self->native_preview_surface_ != nullptr)
                        {
                            self->send_native_media_control_async(
                                self->native_preview_surface_,
                                NativeMediaControl::muted,
                                0);
                        }
                    }
                    return true;
                });
            if (!surface->available())
            {
                release_native_preview_surface();
                present_generic(files_[current_index_]);
                return;
            }
            native_preview_surface_ = surface;
            native_preview_ready_ = false;
            surface->set_double_click_enabled(double_click_fullscreen_enabled_);
            restore_resolved_window_placement(generation);
            update_native_preview_bounds();
            load_native_media_async(
                std::move(surface),
                result.output_path,
                result.native_media_renderer->component_id,
                native_media_settings_generation_.fetch_add(
                    1,
                    std::memory_order_acq_rel) + 1,
                generation,
                preferences.autoplay_video);
            show_component_notice();
            return;
        }
        if (kind == glance::app::PreviewKind::native_document)
        {
            if (result.component_view)
            {
                auto registration = result.component_view;
                winrt::com_ptr<IUnknown> element;
                std::uint64_t session{};
                const glance::contracts::components::ComponentViewHost host{
                    .owner = window_,
                    .preview_token = registration->preview_token,
                    .generation = generation,
                    .context = this,
                    .state_changed = [](void* context, std::uint64_t expected_generation,
                        glance::contracts::components::ComponentViewState state) noexcept {
                        try
                        {
                            const auto self = static_cast<MainWindow*>(context);
                            const auto weak = self->get_weak();
                            self->DispatcherQueue().TryEnqueue([weak, expected_generation, state] {
                                const auto target = weak.get();
                                if (!target || target->content_generation_ != expected_generation ||
                                    !target->active_component_view_) return;
                                using State = glance::contracts::components::ComponentViewState;
                                target->native_preview_ready_ = state == State::ready;
                                target->component_view_failed_ = state == State::failed;
                                target->reveal_deferred_preview();
                            });
                        }
                        catch (...)
                        {
                        }
                    } };
                const auto created = registration->api.create(result.output_path.c_str(),
                    glance::app::current_ui_language().c_str(), &host, element.put(), &session);
                if (FAILED(created) || !element || !session)
                {
                    glance::contracts::log_event(L"Component view creation failed: " + std::to_wstring(created));
                    if (session) registration->api.close(session);
                    present_generic(files_[current_index_]);
                    return;
                }
                active_component_view_ = std::shared_ptr<void>(reinterpret_cast<void*>(session),
                    [registration](void* token) { registration->api.close(reinterpret_cast<std::uint64_t>(token)); });
                component_view_registration_ = registration;
                component_view_session_ = session;
                update_input_activation();
                active_component_preview_ = std::move(result.lease);
                content_preview_kind_ = current_kind_ = kind;
                update_preview_mode_button();
                show_content_panel(kind);
                NativeDocumentPanel().Visibility(Visibility::Collapsed);
                ComponentViewPresenter().Content(element.as<FrameworkElement>());
                ComponentViewPresenter().Visibility(Visibility::Visible);
                NativeDocumentLoadingOverlay().Visibility(Visibility::Collapsed);
                ComponentLoadingText().Visibility(Visibility::Collapsed);
                native_preview_ready_ = false;
                component_view_failed_ = false;
                restore_resolved_window_placement(generation);
                reveal_deferred_preview();
                return;
            }
            if (result.native_renderer == nullptr)
            {
                present_generic(files_[current_index_]);
                return;
            }
            active_component_preview_ = std::move(result.lease);
            content_preview_kind_ = kind;
            current_kind_ = kind;
            update_preview_mode_button();
            show_content_panel(kind);
            NativeDocumentLoadingText().Text(
                ComponentLoadingText().Text().empty()
                    ? winrt::hstring(glance::app::localize(L"Loading"))
                    : ComponentLoadingText().Text());
            NativeDocumentLoadingOverlay().Visibility(Visibility::Visible);
            ComponentLoadingText().Visibility(Visibility::Collapsed);
            native_preview_ready_ = false;
            auto surface = std::make_shared<glance::app::NativePreviewSurface>(
                window_,
                result.native_renderer->host_path,
                active_component_preview_,
                [weak = get_weak()] {
                    if (const auto self = weak.get())
                    {
                        static_cast<void>(self->handle_preview_content_double_click());
                    }
                });
            if (!surface->available())
            {
                present_generic(files_[current_index_]);
                return;
            }
            native_preview_surface_ = surface;
            surface->set_double_click_enabled(double_click_fullscreen_enabled_);
            restore_resolved_window_placement(generation);
            update_native_preview_bounds();
            // Show the loading state while the native document host prepares its content.
            reveal_deferred_preview();
            load_native_preview_async(
                std::move(surface),
                result.output_path,
                generation);
            show_component_notice();
            return;
        }

        if (kind == glance::app::PreviewKind::archive)
        {
            active_component_preview_ = std::move(result.lease);
            active_component_file_directory_ = std::move(result.file_directory);
            active_file_directory_descriptor_ = {};
            active_file_directory_columns_.clear();
            archive_preview_is_directory_ = false;
            content_preview_kind_ = kind;
            current_kind_ = kind;
            update_preview_mode_button();
            update_archive_header_state();
            show_content_panel(kind);
            const auto loading_text = ComponentLoadingText().Text();
            ArchiveStatusText().Text(
                loading_text.empty()
                    ? winrt::hstring(glance::app::localize(L"LoadingArchive"))
                    : loading_text);
            ArchiveEntryTree().RootNodes().Clear();
            FolderEntryList().Items().Clear();
            ComponentLoadingText().Visibility(Visibility::Collapsed);
            restore_resolved_window_placement(generation);
            load_component_file_directory_async(
                active_component_file_directory_,
                {},
                generation);
            show_component_notice();
            return;
        }

        active_component_preview_ = std::move(result.lease);
        active_component_web_preview_ = std::move(result.web_preview);
        active_component_refinement_ =
            kind == glance::app::PreviewKind::image
            ? std::move(result.refinement)
            : nullptr;
        component_refinement_text_ = std::move(result.refinement_text);
        component_refinement_on_zoom_ = result.refinement_on_zoom;
        component_refinement_started_ = false;
        ComponentLoadingText().Visibility(Visibility::Collapsed);
        auto prepared_file = files_[current_index_];
        prepared_file.path = std::move(result.output_path);
        prepared_file.parsing_name = prepared_file.path;
        prepared_file.is_filesystem = true;
        prepared_file.is_cloud_placeholder = false;
        present_resolved_file(prepared_file, kind, generation);
        restore_resolved_window_placement(generation);
        show_component_notice();
    }

    void MainWindow::begin_component_refinement(std::uint64_t generation)
    {
        if (generation != content_generation_ ||
            current_kind_ != glance::app::PreviewKind::image ||
            active_component_refinement_ == nullptr ||
            component_refinement_started_)
        {
            return;
        }
        if (component_refinement_on_zoom_ && ImageScroller().ZoomFactor() <= 1.001F)
        {
            return;
        }

        component_refinement_started_ = true;
        auto notice = component_refinement_text_.empty()
            ? glance::app::localize(L"Loading")
            : component_refinement_text_;
        refine_component_preview_async(
            active_component_refinement_,
            std::move(notice),
            generation);
    }

    fire_and_forget MainWindow::refine_component_preview_async(
        std::shared_ptr<void> refinement,
        std::wstring notice,
        std::uint64_t generation)
    {
        const auto weak = get_weak();
        const auto dispatcher = DispatcherQueue();
        const auto language = glance::app::current_ui_language();
        component_refinement_notice_ = show_preview_message(
            std::move(notice),
            InfoBarSeverity::Informational,
            false);
        co_await resume_background();

        auto result = glance::app::refine_component_preview(
            refinement,
            language);
        static_cast<void>(dispatcher.TryEnqueue([
            weak,
            refinement = std::move(refinement),
            result = std::move(result),
            generation]() mutable {
            const auto lifetime = weak.get();
            if (lifetime == nullptr ||
                generation != lifetime->content_generation_ ||
                refinement != lifetime->active_component_refinement_ ||
                lifetime->current_kind_ != glance::app::PreviewKind::image)
            {
                return;
            }
            if (result.status !=
                    glance::contracts::components::PrepareStatus::success ||
                result.output_path.empty())
            {
                lifetime->active_component_refinement_.reset();
                lifetime->component_refinement_text_.clear();
                lifetime->component_refinement_started_ = false;
                lifetime->dismiss_preview_message(lifetime->component_refinement_notice_);
                if (result.status ==
                    glance::contracts::components::PrepareStatus::cancelled)
                {
                    return;
                }
                lifetime->show_preview_message(
                    result.error_detail.empty()
                        ? glance::app::localize(L"ComponentStateError")
                        : std::move(result.error_detail),
                    InfoBarSeverity::Warning,
                    true);
                return;
            }
            lifetime->apply_component_refinement_async(
                std::move(result),
                std::move(refinement),
                generation);
        }));
    }

    fire_and_forget MainWindow::apply_component_refinement_async(
        glance::app::ComponentPreviewResult result,
        std::shared_ptr<void> refinement,
        std::uint64_t generation)
    {
        try
        {
            const auto path = result.output_path;
            const auto file =
                co_await Windows::Storage::StorageFile::GetFileFromPathAsync(path);
            const auto properties = co_await file.Properties().GetImagePropertiesAsync();
            const auto stream = co_await file.OpenReadAsync();
            Microsoft::UI::Xaml::Media::Imaging::BitmapImage bitmap;
            co_await bitmap.SetSourceAsync(stream);
            if (generation != content_generation_ ||
                refinement != active_component_refinement_ ||
                current_kind_ != glance::app::PreviewKind::image)
            {
                co_return;
            }

            const auto width = properties.Width() != 0
                ? properties.Width()
                : static_cast<std::uint32_t>(bitmap.PixelWidth());
            const auto height = properties.Height() != 0
                ? properties.Height()
                : static_cast<std::uint32_t>(bitmap.PixelHeight());
            active_component_preview_ = std::move(result.lease);
            active_component_refinement_.reset();
            image_full_resolution_requested_ = true;
            image_full_resolution_path_ = path;
            component_refinement_text_.clear();
            component_refinement_started_ = false;
            image_pixel_width_ = width;
            image_pixel_height_ = height;
            image_bits_per_pixel_ = 0;
            ImagePreview().Source(bitmap);
            update_image_fit_surface();
            update_image_zoom_map();
            update_footer_metadata();
            auto_fit_window_to_content(width, height);
            dismiss_preview_message(component_refinement_notice_);
            if (glance::app::footer_field_enabled(
                    footer_preferences_,
                    glance::app::FooterField::media_info))
            {
                load_image_media_info_async(path, generation);
            }
            if (current_index_ < files_.size())
            {
                load_image_metadata_async(
                    files_[current_index_].path,
                    generation,
                    active_component_preview_);
            }
        }
        catch (...)
        {
            if (generation != content_generation_ ||
                refinement != active_component_refinement_)
            {
                co_return;
            }
            active_component_refinement_.reset();
            component_refinement_text_.clear();
            component_refinement_started_ = false;
            dismiss_preview_message(component_refinement_notice_);
            show_preview_message(
                glance::app::localize(L"ComponentStateError"),
                InfoBarSeverity::Warning,
                true);
        }
    }

    void MainWindow::apply_text_preview(
        glance::app::TextPreview preview,
        bool markdown,
        bool web,
        std::uint64_t generation)
    {
        if (generation != content_generation_)
        {
            return;
        }
        text_chunk_loading_ = false;
        if (!preview.error.empty())
        {
            set_text_loading(false);
            if (text_reader_monitored_)
            {
                show_text_preview_error(std::move(preview.error));
                schedule_text_monitor();
                return;
            }
            if (web)
            {
                MarkdownCodeButton().IsEnabled(false);
                MarkdownPreviewButton().IsEnabled(web_preview_available_);
                set_markdown_preview_mode(web_preview_available_);
            }
            else if (current_index_ < files_.size())
            {
                generic_probe_generation_ = generation;
                present_generic(files_[current_index_], false, true);
            }
            show_text_preview_error(std::move(preview.error));
            return;
        }

        auto initial_content = std::move(preview.content);
        text_source_bytes_read_ = preview.bytes_read;
        text_line_endings_ = std::move(preview.line_endings);
        update_footer_metadata();
        current_text_ = markdown ? initial_content : std::wstring{};
        current_text_reader_ = std::move(preview.reader);
        current_text_has_more_ = preview.has_more;
        text_chunk_loading_ = false;
        if (current_text_encoding_ == glance::app::TextEncoding::automatic)
        {
            EncodingSelector().Content(box_value(preview.encoding));
        }
        TextEncodingText().Text(L"");

        if (text_editor_ != nullptr)
        {
            text_editor_->clear();
            if (text_reader_monitored_)
            {
                text_editor_->refresh_text(initial_content, false,
                    false, current_text_has_more_, preview.undecodable_bytes);
            }
            else
            {
                text_editor_->append_text(initial_content, preview.undecodable_bytes);
            }
        }
        update_line_number_visibility();
        set_text_loading(false);
        ensure_text_viewport_filled();
        schedule_text_search(true);

        schedule_text_monitor();

        if (markdown)
        {
            if (web_preview_available_ && web_view_ready_ && !current_text_has_more_)
            {
                render_markdown();
            }
            MarkdownPreviewButton().IsEnabled(
                web_preview_available_ && !current_text_has_more_);
            set_markdown_preview_mode(
                web_preview_available_ && !current_text_has_more_ && markdown_preview_);
        }
        else if (web)
        {
            MarkdownPreviewButton().IsEnabled(web_preview_available_);
            MarkdownCodeButton().IsEnabled(true);
            set_markdown_preview_mode(web_preview_available_ && markdown_preview_);
        }
        reveal_deferred_preview();
    }

    fire_and_forget MainWindow::load_next_text_chunk_async(std::uint64_t generation)
    {
        if (text_reader_monitored_ && current_text_has_more_)
        {
            text_refresh_requested_ = true;
            refresh_monitored_text_async();
            co_return;
        }
        if (text_chunk_loading_ || !current_text_has_more_ || current_text_reader_ == nullptr)
        {
            co_return;
        }

        text_chunk_loading_ = true;
        const auto lifetime = get_strong();
        const auto dispatcher = DispatcherQueue();
        const auto reader = current_text_reader_;
        co_await resume_background();
        auto preview = glance::app::load_next_text_preview_chunk(reader, text_chunk_bytes);
        static_cast<void>(dispatcher.TryEnqueue(
            [lifetime, preview = std::move(preview), generation]() mutable {
                if (generation != lifetime->content_generation_)
                {
                    return;
                }
                lifetime->text_chunk_loading_ = false;
                if (!preview.error.empty())
                {
                    lifetime->current_text_has_more_ = false;
                    lifetime->current_text_reader_.reset();
                    lifetime->set_text_loading(false);
                    lifetime->show_text_preview_error(std::move(preview.error));
                    lifetime->text_search_loading_ = false;
                    lifetime->text_search_error_ = glance::app::TextSearchError::failed;
                    lifetime->update_text_search_status();
                    return;
                }

                auto appended = std::move(preview.content);
                lifetime->text_source_bytes_read_ += preview.bytes_read;
                lifetime->text_line_endings_ = std::move(preview.line_endings);
                lifetime->update_footer_metadata();
                lifetime->current_text_reader_ = std::move(preview.reader);
                lifetime->current_text_has_more_ = preview.has_more;
                if (lifetime->current_text_markdown_)
                {
                    lifetime->current_text_.append(appended);
                }
                if (lifetime->text_editor_ != nullptr)
                {
                    lifetime->text_editor_->append_text(appended, preview.undecodable_bytes);
                }
                lifetime->set_text_loading(false);
                lifetime->ensure_text_viewport_filled();
                lifetime->schedule_text_monitor();
                lifetime->schedule_text_search(true);
                glance::contracts::log_event(
                    L"Incremental text chunk applied: characters=" +
                    std::to_wstring(appended.size()) +
                    L", has_more=" +
                    std::to_wstring(lifetime->current_text_has_more_));
                if (lifetime->current_text_markdown_)
                {
                    if (lifetime->web_preview_available_ &&
                        lifetime->web_view_ready_ &&
                        !lifetime->current_text_has_more_)
                    {
                        lifetime->render_markdown();
                    }
                    lifetime->MarkdownPreviewButton().IsEnabled(
                        lifetime->web_preview_available_ &&
                        !lifetime->current_text_has_more_);
                }
            }));
    }

    void MainWindow::stop_text_monitor()
    {
        if (text_monitor_timer_ != nullptr)
        {
            text_monitor_timer_.Stop();
        }
    }

    void MainWindow::schedule_text_monitor()
    {
        stop_text_monitor();
        if (text_refresh_requested_ && !text_chunk_loading_)
        {
            refresh_monitored_text_async();
            return;
        }
        if (!visible_ || !text_monitor_enabled_ ||
            current_kind_ != glance::app::PreviewKind::text || current_text_json_ || current_text_csv_ ||
            current_text_path_.empty() || text_chunk_loading_)
        {
            return;
        }
        if (text_monitor_timer_ == nullptr)
        {
            text_monitor_timer_ = DispatcherTimer();
            text_monitor_timer_.Tick([weak = get_weak()](auto const&, auto const&) {
                if (auto self = weak.get())
                {
                    self->stop_text_monitor();
                    self->refresh_monitored_text_async();
                }
            });
        }
        text_monitor_timer_.Interval(std::chrono::milliseconds(1000));
        text_monitor_timer_.Start();
    }

    fire_and_forget MainWindow::refresh_monitored_text_async()
    {
        if (text_chunk_loading_ || !visible_ || (!text_monitor_enabled_ && !text_refresh_requested_) ||
            current_kind_ != glance::app::PreviewKind::text || current_text_json_ || current_text_csv_ ||
            current_text_path_.empty())
        {
            co_return;
        }
        stop_text_monitor();
        text_chunk_loading_ = true;
        const auto generation = content_generation_;
        const auto reader = current_text_reader_;
        const bool restart = !text_reader_monitored_ || reader == nullptr;
        const auto monitor_epoch = text_monitor_epoch_;
        const auto path = current_text_path_;
        const auto encoding = current_text_encoding_;
        const auto weak = get_weak();
        const auto dispatcher = DispatcherQueue();
        co_await resume_background();
        glance::app::TextPreview result;
        try
        {
            result = restart
                ? glance::app::load_text_preview(path, text_chunk_bytes, encoding, true)
                : glance::app::load_next_text_preview_chunk(reader, text_chunk_bytes);
            result.replace_content = result.replace_content || restart;
        }
        catch (...)
        {
            result.retry_later = true;
        }
        static_cast<void>(dispatcher.TryEnqueue(
            [weak, reader, generation, monitor_epoch, result = std::move(result)]() mutable {
                const auto self = weak.get();
                if (!self || generation != self->content_generation_ ||
                    reader != self->current_text_reader_ || !self->visible_)
                {
                    glance::app::cancel_text_preview_read(result.reader);
                    return;
                }
                self->text_chunk_loading_ = false;
                if (monitor_epoch != self->text_monitor_epoch_)
                {
                    self->text_reader_monitored_ = false;
                    self->schedule_text_monitor();
                    return;
                }
                if (!result.retry_later && result.error.empty())
                {
                    if (reader == nullptr)
                    {
                        self->dismiss_preview_message(self->text_error_notice_);
                    }
                    self->current_text_reader_ = std::move(result.reader);
                    self->text_line_endings_ = std::move(result.line_endings);
                    self->update_footer_metadata();
                    self->text_reader_monitored_ = true;
                    self->current_text_has_more_ = result.has_more;
                    if (self->text_editor_ && (result.replace_content || !result.content.empty()))
                    {
                        self->text_source_bytes_read_ = result.replace_content ? result.bytes_read : self->text_source_bytes_read_ + result.bytes_read;
                        self->text_editor_->refresh_text(result.content, result.replace_content,
                            true,
                            result.has_more, result.undecodable_bytes);
                        self->schedule_text_search(true);
                    }
                    if (self->current_text_encoding_ == glance::app::TextEncoding::automatic &&
                        !result.encoding.empty())
                    {
                        self->EncodingSelector().Content(box_value(result.encoding));
                    }
                    if (result.has_more)
                    {
                        self->text_refresh_requested_ = true;
                        // One chunk per dispatcher turn bounds memory and lets input run.
                        self->DispatcherQueue().TryEnqueue([weak, generation] {
                            if (auto window = weak.get(); window && generation == window->content_generation_)
                            {
                                window->refresh_monitored_text_async();
                            }
                        });
                        return;
                    }
                }
                self->text_refresh_requested_ = false;
                self->schedule_text_monitor();
            }));
    }

    void MainWindow::start_json_preview(
        const std::wstring& path,
        std::uint64_t generation,
        glance::app::TextEncoding encoding)
    {
        if (json_parser_ != nullptr)
        {
            json_parser_->cancel();
        }
        cancel_json_depth_command();
        json_nodes_.clear();
        json_children_.clear();
        json_visible_rows_.clear();
        json_expanded_nodes_.clear();
        json_visible_child_counts_.clear();
        json_pending_child_batches_.clear();
        json_animating_rows_.clear();
        if (json_row_animation_timer_ != nullptr)
        {
            json_row_animation_timer_.Stop();
        }
        json_statistics_ = {};
        JsonTreeList().Items().Clear();
        json_parse_complete_ = false;
        json_index_truncated_ = false;
        json_tree_available_ = true;
        JsonTreeButton().IsEnabled(true);
        JsonParsingText().Text(glance::app::localize(L"JsonParsingText"));
        update_json_statistics();
        JsonParsingOverlay().Visibility(Visibility::Visible);
        JsonTreeHost().Visibility(
            json_tree_mode_ ? Visibility::Visible : Visibility::Collapsed);
        auto parser = std::make_shared<glance::app::JsonPreviewParser>(
            path,
            encoding,
            current_text_json_lines_);
        json_parser_ = parser;
        parse_json_batch_async(std::move(parser), generation);
    }

    fire_and_forget MainWindow::parse_json_batch_async(
        std::shared_ptr<glance::app::JsonPreviewParser> parser,
        std::uint64_t generation)
    {
        const auto lifetime = get_strong();
        const auto dispatcher = DispatcherQueue();
        glance::app::JsonParseBatch batch;
        try
        {
            co_await resume_background();
            batch = parser->parse_next_batch();
        }
        catch (...)
        {
            batch.fatal_error = true;
        }
        static_cast<void>(dispatcher.TryEnqueue([
            lifetime,
            parser = std::move(parser),
            batch = std::move(batch),
            generation]() mutable {
            lifetime->apply_json_parse_batch(
                std::move(parser),
                std::move(batch),
                generation);
        }));
    }

    void MainWindow::apply_json_parse_batch(
        std::shared_ptr<glance::app::JsonPreviewParser> parser,
        glance::app::JsonParseBatch batch,
        std::uint64_t generation)
    {
        if (generation != content_generation_ || parser != json_parser_)
        {
            parser->cancel();
            return;
        }
        if (batch.cancelled)
        {
            return;
        }

        for (auto& node : batch.added_nodes)
        {
            if (node.id >= json_nodes_.size())
            {
                json_nodes_.resize(node.id + 1);
            }
            json_nodes_[node.id] = node;
            if (node.parent_id != glance::app::json_no_parent)
            {
                json_children_[node.parent_id].push_back(node.id);
            }
            else if (json_container(node.kind))
            {
                json_expanded_nodes_.insert(node.id);
                json_visible_child_counts_[node.id] = json_preloaded_child_count;
            }
            if (json_depth_command_limit_.has_value() &&
                json_container(node.kind) &&
                node.depth < *json_depth_command_limit_)
            {
                json_expanded_nodes_.insert(node.id);
                json_visible_child_counts_[node.id] = json_preloaded_child_count;
            }
        }
        for (auto& update : batch.updated_nodes)
        {
            if (update.id < json_nodes_.size())
            {
                auto& node = json_nodes_[update.id];
                node.child_count = update.child_count;
                node.complete = update.complete;
                if (update.replace_kind_and_value)
                {
                    node.kind = update.kind;
                    node.value = std::move(update.value);
                }
                if (json_depth_command_limit_.has_value() &&
                    json_container(node.kind) &&
                    node.depth < *json_depth_command_limit_)
                {
                    json_expanded_nodes_.insert(node.id);
                    json_visible_child_counts_[node.id] = std::max(
                        json_visible_child_counts_[node.id],
                        json_preloaded_child_count);
                }
            }
        }

        for (auto iterator = json_pending_child_batches_.begin();
             iterator != json_pending_child_batches_.end();)
        {
            const auto parent_id = *iterator;
            const auto available = json_children_[parent_id].size();
            auto& shown = json_visible_child_counts_[parent_id];
            if (available > shown)
            {
                shown = std::min(available, shown + json_preloaded_child_count);
                iterator = json_pending_child_batches_.erase(iterator);
            }
            else if (batch.complete)
            {
                iterator = json_pending_child_batches_.erase(iterator);
            }
            else
            {
                ++iterator;
            }
        }
        json_statistics_ = batch.statistics;
        update_json_statistics();

        if (!json_nodes_.empty())
        {
            JsonParsingOverlay().Visibility(Visibility::Collapsed);
        }
        json_parse_complete_ = batch.complete;
        schedule_text_search(true);
        sync_json_projection(json_depth_command_limit_.has_value());

        if (batch.fatal_error)
        {
            json_tree_available_ = false;
            JsonTreeButton().IsEnabled(false);
            JsonParsingOverlay().Visibility(Visibility::Collapsed);
            set_json_tree_mode(false);
            show_preview_message(
                glance::app::localize_format(
                    L"JsonParseErrorFormat",
                    {
                        std::to_wstring(batch.error_line),
                        std::to_wstring(batch.error_column),
                    }),
                InfoBarSeverity::Warning,
                true,
                5000);
            return;
        }
        if (batch.index_truncated && !json_index_truncated_)
        {
            json_index_truncated_ = true;
            show_preview_message(
                glance::app::localize(L"JsonTreeTruncated"),
                InfoBarSeverity::Warning,
                true,
                5000);
        }
        if (batch.complete)
        {
            if (json_depth_command_queue_.empty())
            {
                json_depth_command_limit_.reset();
            }
            JsonParsingOverlay().Visibility(Visibility::Collapsed);
            return;
        }
        parse_json_batch_async(std::move(parser), generation);
    }

    void MainWindow::reset_json_preview() noexcept
    {
        if (json_parser_ != nullptr)
        {
            json_parser_->cancel();
            json_parser_.reset();
        }
        cancel_json_depth_command();
        json_nodes_.clear();
        json_children_.clear();
        json_visible_rows_.clear();
        json_expanded_nodes_.clear();
        json_visible_child_counts_.clear();
        json_pending_child_batches_.clear();
        json_animating_rows_.clear();
        if (json_row_animation_timer_ != nullptr)
        {
            json_row_animation_timer_.Stop();
        }
        json_statistics_ = {};
        current_text_json_ = false;
        current_text_json_lines_ = false;
        json_tree_mode_ = false;
        json_tree_available_ = false;
        json_parse_complete_ = false;
        json_index_truncated_ = false;
        try
        {
            JsonTreeList().Items().Clear();
            update_json_statistics();
            JsonTreeHost().Visibility(Visibility::Collapsed);
            JsonParsingOverlay().Visibility(Visibility::Collapsed);
            JsonModeButtons().Visibility(Visibility::Collapsed);
        }
        catch (...)
        {
        }
    }

    void MainWindow::append_json_projection(
        std::size_t node_id,
        std::vector<std::uint64_t>& projection) const
    {
        if (node_id >= json_nodes_.size())
        {
            return;
        }
        const auto& node = json_nodes_[node_id];
        projection.push_back(static_cast<std::uint64_t>(node_id));
        if (!json_container(node.kind) ||
            !json_expanded_nodes_.contains(node_id))
        {
            return;
        }

        const auto children = json_children_.find(node_id);
        const auto available = children == json_children_.end()
            ? 0
            : children->second.size();
        const auto requested = json_visible_child_counts_.contains(node_id)
            ? json_visible_child_counts_.at(node_id)
            : json_child_batch_size;
        const auto visible = std::min(available, requested);
        for (std::size_t index = 0; index < visible; ++index)
        {
            append_json_projection(children->second[index], projection);
        }
        if (visible < available || (!node.complete && !json_parse_complete_))
        {
            projection.push_back(
                json_sentinel_mask | static_cast<std::uint64_t>(node_id));
        }
    }

    void MainWindow::sync_json_projection(bool animate_insertions)
    {
        std::vector<std::uint64_t> projection;
        if (!json_nodes_.empty())
        {
            append_json_projection(0, projection);
        }
        if (projection == json_visible_rows_)
        {
            refresh_realized_json_rows();
            return;
        }

        auto items = JsonTreeList().Items();
        const std::unordered_set<std::uint64_t> projected_rows(
            projection.begin(),
            projection.end());
        std::vector<std::uint64_t> retained_rows;
        retained_rows.reserve(std::min(
            json_visible_rows_.size(),
            projection.size()));
        std::uint32_t retained_index{};
        for (const auto row_id : json_visible_rows_)
        {
            if (projected_rows.contains(row_id))
            {
                retained_rows.push_back(row_id);
                ++retained_index;
            }
            else
            {
                items.RemoveAt(retained_index);
            }
        }

        if (animate_insertions)
        {
            json_animating_rows_.clear();
        }
        std::size_t next_retained{};
        for (std::size_t index = 0; index < projection.size(); ++index)
        {
            if (next_retained < retained_rows.size() &&
                projection[index] == retained_rows[next_retained])
            {
                ++next_retained;
                continue;
            }
            items.InsertAt(
                static_cast<std::uint32_t>(index),
                box_value(projection[index]));
            if (animate_insertions &&
                (projection[index] & json_sentinel_mask) == 0)
            {
                json_animating_rows_.insert(projection[index]);
            }
        }
        if (animate_insertions && !json_animating_rows_.empty())
        {
            if (json_row_animation_timer_ == nullptr)
            {
                json_row_animation_timer_ = DispatcherTimer();
                json_row_animation_timer_.Interval(std::chrono::milliseconds(280));
                const auto weak = get_weak();
                json_row_animation_timer_.Tick([
                    weak](IInspectable const&, IInspectable const&) {
                    if (const auto self = weak.get())
                    {
                        self->json_row_animation_timer_.Stop();
                        self->json_animating_rows_.clear();
                    }
                });
            }
            json_row_animation_timer_.Stop();
            json_row_animation_timer_.Start();
        }
        json_visible_rows_ = std::move(projection);
        refresh_realized_json_rows();
    }

    void MainWindow::apply_json_depth_command(std::uint32_t maximum_depth)
    {
        cancel_json_depth_command();
        json_depth_command_limit_ = maximum_depth;

        if (maximum_depth != json_all_depth)
        {
            std::erase_if(json_expanded_nodes_, [this, maximum_depth](std::size_t node_id) {
                return node_id < json_nodes_.size() &&
                    node_id != 0 &&
                    json_nodes_[node_id].depth >= maximum_depth;
            });
        }
        if (json_nodes_.empty() || !json_container(json_nodes_.front().kind))
        {
            json_depth_command_limit_.reset();
            sync_json_projection();
            return;
        }

        json_depth_command_queue_.push_back(0);
        json_depth_queued_nodes_.insert(0);
        process_json_depth_command(json_depth_command_generation_);
    }

    void MainWindow::process_json_depth_command(std::uint64_t command_generation)
    {
        if (command_generation != json_depth_command_generation_ ||
            !json_depth_command_limit_.has_value())
        {
            return;
        }

        const auto maximum_depth = *json_depth_command_limit_;
        std::size_t processed{};
        while (!json_depth_command_queue_.empty() &&
               processed < json_depth_command_batch_size)
        {
            const auto node_id = json_depth_command_queue_.front();
            json_depth_command_queue_.pop_front();
            ++processed;
            if (node_id >= json_nodes_.size())
            {
                continue;
            }

            const auto& node = json_nodes_[node_id];
            if (!json_container(node.kind) || node.depth >= maximum_depth)
            {
                continue;
            }
            json_expanded_nodes_.insert(node_id);
            json_visible_child_counts_[node_id] = std::max(
                json_visible_child_counts_[node_id],
                json_preloaded_child_count);

            const auto children = json_children_.find(node_id);
            if (children == json_children_.end())
            {
                continue;
            }
            for (const auto child_id : children->second)
            {
                if (child_id < json_nodes_.size() &&
                    json_container(json_nodes_[child_id].kind) &&
                    json_nodes_[child_id].depth < maximum_depth &&
                    json_depth_queued_nodes_.insert(child_id).second)
                {
                    json_depth_command_queue_.push_back(child_id);
                }
            }
        }

        sync_json_projection(true);
        if (!json_depth_command_queue_.empty())
        {
            const auto weak = get_weak();
            static_cast<void>(DispatcherQueue().TryEnqueue([
                weak,
                command_generation] {
                if (const auto self = weak.get())
                {
                    self->process_json_depth_command(command_generation);
                }
            }));
            return;
        }

        json_depth_queued_nodes_.clear();
        if (json_parse_complete_)
        {
            json_depth_command_limit_.reset();
        }
    }

    void MainWindow::cancel_json_depth_command() noexcept
    {
        ++json_depth_command_generation_;
        json_depth_command_limit_.reset();
        json_depth_command_queue_.clear();
        json_depth_queued_nodes_.clear();
    }

    void MainWindow::update_json_statistics()
    {
        JsonStatisticsText().Text(glance::app::localize_format(
            L"JsonStatisticsFormat",
            {
                std::to_wstring(json_statistics_.object_count),
                std::to_wstring(json_statistics_.array_count),
                std::to_wstring(json_statistics_.value_count),
                std::to_wstring(json_statistics_.maximum_depth),
            }));

        const std::array depth_buttons{
            JsonDepth1Button(),
            JsonDepth2Button(),
            JsonDepth3Button(),
            JsonDepth4Button(),
            JsonDepth5Button(),
        };
        for (std::size_t index = 0; index < depth_buttons.size(); ++index)
        {
            depth_buttons[index].Visibility(
                json_statistics_.maximum_depth > index
                    ? Visibility::Visible
                    : Visibility::Collapsed);
        }
        JsonExpandAllButton().Visibility(
            json_statistics_.maximum_depth > 0
                ? Visibility::Visible
                : Visibility::Collapsed);
    }

    void MainWindow::request_more_json_children(std::size_t parent_id)
    {
        if (!json_pending_child_batches_.insert(parent_id).second)
        {
            return;
        }
        const auto weak = get_weak();
        static_cast<void>(DispatcherQueue().TryEnqueue(
            Microsoft::UI::Dispatching::DispatcherQueuePriority::Normal,
            [weak, parent_id] {
                const auto self = weak.get();
                if (!self || !self->json_pending_child_batches_.contains(parent_id))
                {
                    return;
                }
                const auto available = self->json_children_[parent_id].size();
                auto& shown = self->json_visible_child_counts_[parent_id];
                if (available > shown)
                {
                    shown = std::min(available, shown + json_preloaded_child_count);
                    self->json_pending_child_batches_.erase(parent_id);
                    self->sync_json_projection();
                }
                else if (self->json_parse_complete_)
                {
                    self->json_pending_child_batches_.erase(parent_id);
                    self->sync_json_projection();
                }
            }));
    }

    fire_and_forget MainWindow::render_markdown()
    {
        if (!web_preview_available_ || !web_view_ready_ || text_chunk_loading_ || current_text_has_more_)
        {
            co_return;
        }
        const auto lifetime = get_strong();
        const auto dispatcher = DispatcherQueue();
        const auto markdown = current_text_;
        const auto preferences = text_preferences_;
        const auto render_generation = ++markdown_render_generation_;
        const bool dark_theme = RootGrid().ActualTheme() == ElementTheme::Dark;
        const auto generation = content_generation_;
        co_await resume_background();
        auto html = glance::app::render_markdown_html(markdown, dark_theme, preferences);
        static_cast<void>(dispatcher.TryEnqueue(
            [lifetime, html = std::move(html), generation, render_generation]() mutable {
                if (generation == lifetime->content_generation_ &&
                    render_generation == lifetime->markdown_render_generation_ &&
                    lifetime->web_view_ready_)
                {
                    lifetime->render_markdown_async(std::move(html), generation);
                }
            }));
    }

    fire_and_forget MainWindow::initialize_markdown_web_view_async(std::uint64_t generation)
    {
        if (web_view_ready_ || web_view_initializing_)
        {
            co_return;
        }

        const auto lifetime = get_strong();
        web_view_initializing_ = true;
        try
        {
            const auto web_view = ensure_web_view_control();
            const auto environment =
                co_await glance::app::shared_webview_environment_async();
            co_await web_view.EnsureCoreWebView2Async(environment);
            co_await configure_web_view_core(web_view.CoreWebView2());
            web_view_ready_ = true;
            web_view_initializing_ = false;
            if (current_text_markdown_ && web_preview_available_ &&
                !text_chunk_loading_ && !current_text_has_more_)
            {
                render_markdown();
            }
        }
        catch (const hresult_error& error)
        {
            web_view_initializing_ = false;
            glance::contracts::log_event(
                L"Markdown WebView initialization failed: " + std::wstring(error.message()));
            if (generation == content_generation_ || current_text_markdown_)
            {
                web_preview_available_ = false;
                MarkdownModeButtons().Visibility(Visibility::Collapsed);
                MarkdownPreviewButton().IsEnabled(false);
                set_markdown_preview_mode(false);
            }
        }
    }

    fire_and_forget MainWindow::render_markdown_async(std::wstring html, std::uint64_t generation)
    {
        const auto lifetime = get_strong();
        try
        {
            if (generation != content_generation_ || !web_view_ready_ ||
                web_preview_ == nullptr)
            {
                co_return;
            }

            const auto web_view = web_preview_;
            const auto core = web_view.CoreWebView2();
            clear_web_resource_mappings(core);
            const auto parent = std::filesystem::path(current_text_path_).parent_path();
            if (!parent.empty())
            {
                constexpr wchar_t markdown_host[] =
                    L"glance-markdown-assets.invalid";
                core.SetVirtualHostNameToFolderMapping(
                    markdown_host,
                    parent.c_str(),
                    Microsoft::Web::WebView2::Core::
                        CoreWebView2HostResourceAccessKind::DenyCors);
                web_resource_mapping_hosts_.emplace_back(markdown_host);
            }
            web_content_ready_ = false;
            web_navigation_generation_ = generation;
            web_navigation_id_ = 0;
            web_view.Opacity(0.0);
            WebPreviewHost().Visibility(markdown_preview_ ? Visibility::Visible : Visibility::Collapsed);
            web_view.NavigateToString(html);
            web_preview_available_ = true;
            update_web_view_idle_state();
        }
        catch (const hresult_error& error)
        {
            glance::contracts::log_event(
                L"Markdown WebView initialization failed: " + std::wstring(error.message()));
            if (generation == content_generation_)
            {
                web_preview_available_ = false;
                MarkdownModeButtons().Visibility(Visibility::Collapsed);
                MarkdownPreviewButton().IsEnabled(false);
                set_markdown_preview_mode(false);
            }
        }
    }

    fire_and_forget MainWindow::render_web_document_async(
        std::wstring path,
        std::uint64_t generation)
    {
        const auto lifetime = get_strong();
        const auto component_web_preview = active_component_web_preview_;
        try
        {
            const auto file_url = component_web_preview == nullptr
                ? file_url_from_path(path)
                : std::optional<std::wstring>{};
            if (component_web_preview == nullptr && !file_url.has_value())
            {
                throw hresult_error(E_INVALIDARG, L"Unable to create a file URL.");
            }

            const auto web_view = ensure_web_view_control();
            const auto environment =
                co_await glance::app::shared_webview_environment_async();
            co_await web_view.EnsureCoreWebView2Async(environment);
            co_await configure_web_view_core(web_view.CoreWebView2());
            web_view_ready_ = true;
            if (generation != content_generation_ ||
                current_kind_ != glance::app::PreviewKind::web)
            {
                co_return;
            }

            const auto core = web_view.CoreWebView2();
            clear_web_resource_mappings(core);
            if (component_web_preview != nullptr)
            {
                for (const auto& mapping : component_web_preview->mappings)
                {
                    core.SetVirtualHostNameToFolderMapping(
                        mapping.host_name,
                        mapping.folder_path,
                        mapping.access_kind ==
                                glance::contracts::components::
                                    WebResourceAccessKind::allow
                            ? Microsoft::Web::WebView2::Core::
                                CoreWebView2HostResourceAccessKind::Allow
                            : Microsoft::Web::WebView2::Core::
                                CoreWebView2HostResourceAccessKind::DenyCors);
                    web_resource_mapping_hosts_.push_back(mapping.host_name);
                }
            }
            web_content_ready_ = false;
            web_navigation_generation_ = generation;
            web_navigation_id_ = 0;
            web_view.Opacity(0.0);
            WebPreviewHost().Visibility(markdown_preview_ ? Visibility::Visible : Visibility::Collapsed);
            core.Navigate(
                component_web_preview != nullptr
                    ? component_web_preview->navigation_uri
                    : *file_url);
            web_preview_available_ = true;
            MarkdownPreviewButton().IsEnabled(true);
            update_web_view_idle_state();
        }
        catch (const hresult_error& error)
        {
            glance::contracts::log_event(
                L"Web document initialization failed: " + std::wstring(error.message()));
            if (generation == content_generation_ &&
                current_kind_ == glance::app::PreviewKind::web)
            {
                web_preview_available_ = false;
                MarkdownModeButtons().Visibility(Visibility::Collapsed);
                MarkdownPreviewButton().IsEnabled(false);
                set_markdown_preview_mode(false);
            }
        }
    }

    WebView2 MainWindow::ensure_web_view_control()
    {
        if (web_preview_ == nullptr)
        {
            web_preview_ = WebView2();
            web_preview_.HorizontalAlignment(HorizontalAlignment::Stretch);
            web_preview_.VerticalAlignment(VerticalAlignment::Stretch);
            web_preview_.Opacity(0.0);
            web_preview_.Visibility(
                xaml_modal_overlay_active_
                    ? Visibility::Collapsed
                    : Visibility::Visible);
            WebPreviewHost().Children().Append(web_preview_);
        }
        const bool dark_theme = RootGrid().ActualTheme() == ElementTheme::Dark;
        web_preview_.DefaultBackgroundColor(
            current_text_web_
                ? dark_theme
                    ? Windows::UI::Color{ 255, 32, 32, 32 }
                    : Windows::UI::Color{ 255, 255, 255, 255 }
                : Windows::UI::Color{ 0, 0, 0, 0 });
        return web_preview_;
    }

    Windows::Foundation::IAsyncAction MainWindow::configure_web_view_core(
        Microsoft::Web::WebView2::Core::CoreWebView2 const& core)
    {
        const auto lifetime = get_strong();
        static_cast<void>(lifetime);
        const auto settings = core.Settings();
        settings.AreDefaultContextMenusEnabled(false);
        settings.AreDevToolsEnabled(false);
        settings.IsStatusBarEnabled(false);
        if (web_view_handlers_registered_)
        {
            co_return;
        }

        co_await core.AddScriptToExecuteOnDocumentCreatedAsync(
            std::wstring(web_double_click_fullscreen_script) + L"(" +
            std::to_wstring(glance::app::fullscreen_double_click_interval(GetDoubleClickTime())) + L");");

        const auto weak = get_weak();
        core.NavigationStarting(
            [weak](auto const&, auto const& args) {
                if (const auto self = weak.get();
                    self != nullptr &&
                    self->web_navigation_generation_ == self->content_generation_)
                {
                    self->web_navigation_id_ = args.NavigationId();
                }
            });
        core.DOMContentLoaded(
            [weak](auto const& sender, auto const& args) -> fire_and_forget {
                const auto self = weak.get();
                if (self == nullptr ||
                    self->web_navigation_generation_ != self->content_generation_ ||
                    self->web_navigation_id_ == 0 ||
                    args.NavigationId() != self->web_navigation_id_)
                {
                    co_return;
                }

                try
                {
                    sender.PostWebMessageAsString(
                        self->double_click_fullscreen_enabled_
                            ? web_double_click_fullscreen_enabled
                            : web_double_click_fullscreen_disabled);
                    const auto script = L"requestAnimationFrame(() => requestAnimationFrame(() => "
                        L"chrome.webview.postMessage('glance:paint-ready:" +
                        std::to_wstring(self->web_navigation_generation_) + L":" +
                        std::to_wstring(self->web_navigation_id_) + L"')));";
                    co_await sender.ExecuteScriptAsync(script);
                }
                catch (const hresult_error& error)
                {
                    glance::contracts::log_event(
                        L"Web preview readiness failed: " + std::wstring(error.message()));
                }
            });
        core.NavigationCompleted(
            [weak](auto const&, auto const& args) {
                const auto self = weak.get();
                if (self == nullptr ||
                    self->web_navigation_generation_ != self->content_generation_ ||
                    args.NavigationId() != self->web_navigation_id_ ||
                    args.IsSuccess())
                {
                    return;
                }

                glance::contracts::log_event(
                    L"Web preview navigation failed. Status=" +
                    std::to_wstring(static_cast<int>(args.WebErrorStatus())));
            });
        core.WebMessageReceived(
            [weak](auto const&, auto const& args) {
                if (const auto self = weak.get();
                    self != nullptr &&
                    self->web_navigation_generation_ == self->content_generation_)
                {
                    try
                    {
                        const std::wstring message =
                            args.TryGetWebMessageAsString().c_str();
                        if (message == L"glance:paint-ready:" +
                            std::to_wstring(self->web_navigation_generation_) + L":" +
                            std::to_wstring(self->web_navigation_id_))
                        {
                            self->web_content_ready_ = true;
                            self->web_preview_.Opacity(1.0);
                            self->reveal_deferred_preview();
                            self->update_web_view_idle_state();
                            return;
                        }
                        if (message == web_toggle_fullscreen)
                        {
                            static_cast<void>(self->handle_preview_content_double_click());
                            return;
                        }
                        glance::contracts::log_event(
                            L"Web preview: " + message);
                    }
                    catch (...)
                    {
                    }
                }
            });
        web_view_handlers_registered_ = true;
    }

    void MainWindow::clear_web_resource_mappings(
        Microsoft::Web::WebView2::Core::CoreWebView2 const& core) noexcept
    {
        for (const auto& host : web_resource_mapping_hosts_)
        {
            try
            {
                core.ClearVirtualHostNameToFolderMapping(host);
            }
            catch (...)
            {
            }
        }
        web_resource_mapping_hosts_.clear();
    }

    void MainWindow::clear_web_view_content() noexcept
    {
        web_preview_available_ = false;
        web_content_ready_ = false;
        web_navigation_generation_ = 0;
        web_navigation_id_ = 0;
        try
        {
            if (web_preview_ != nullptr)
            {
                if (const auto core = web_preview_.CoreWebView2())
                {
                    core.Stop();
                    clear_web_resource_mappings(core);
                }
                web_preview_.Opacity(0.0);
            }
        }
        catch (...)
        {
        }
        WebPreviewHost().Visibility(Visibility::Collapsed);
        update_web_view_idle_state();
    }

    void MainWindow::update_web_view_idle_state()
    {
        if (web_view_idle_timer_ == nullptr)
        {
            return;
        }
        web_view_idle_timer_.Stop();
        if (web_preview_ == nullptr)
        {
            return;
        }
        const bool active = visible_ && !basic_info_mode_ && markdown_preview_ &&
            (current_kind_ == glance::app::PreviewKind::markdown ||
             current_kind_ == glance::app::PreviewKind::web) &&
            WebPreviewHost().Visibility() == Visibility::Visible;
        if (!active)
        {
            web_view_idle_timer_.Start();
        }
    }

    void MainWindow::release_web_view_control() noexcept
    {
        if (web_view_idle_timer_ != nullptr)
        {
            web_view_idle_timer_.Stop();
        }
        if (web_preview_ == nullptr)
        {
            return;
        }
        const auto web_view = web_preview_;
        web_preview_ = nullptr;
        web_view_initializing_ = false;
        web_view_ready_ = false;
        web_view_handlers_registered_ = false;
        web_content_ready_ = false;
        web_navigation_generation_ = 0;
        web_navigation_id_ = 0;
        try
        {
            if (const auto core = web_view.CoreWebView2())
            {
                clear_web_resource_mappings(core);
            }
            WebPreviewHost().Visibility(Visibility::Collapsed);
            WebPreviewHost().Children().Clear();
        }
        catch (...)
        {
        }
        try
        {
            web_view.Close();
        }
        catch (...)
        {
        }
    }

    void MainWindow::set_text_loading(bool loading)
    {
        text_loading_ = loading;
        TextLoadingText().Text(loading ? glance::app::localize(L"Loading") : L"");
        TextLoadingOverlay().Visibility(
            loading && !json_tree_mode_ && !csv_table_mode_
                ? Visibility::Visible
                : Visibility::Collapsed);
        update_text_editor_visibility();
    }

    bool MainWindow::ensure_text_editor()
    {
        if (text_editor_ != nullptr)
        {
            return text_editor_->available();
        }

        const auto weak = get_weak();
        text_editor_ = std::make_unique<glance::app::ScintillaTextView>(
            window_,
            [weak] {
                if (const auto self = weak.get())
                {
                    self->ensure_text_viewport_filled();
                }
            },
            [weak](int steps) {
                if (const auto self = weak.get())
                {
                    self->adjust_text_font_size(steps);
                }
            },
            [weak] {
                if (const auto self = weak.get())
                {
                    return self->handle_preview_content_double_click();
                }
                return false;
            });
        if (!text_editor_->available())
        {
            return false;
        }
        text_editor_->set_search_key_callback([weak](UINT, WPARAM key) {
            if (const auto self = weak.get()) return self->handle_text_search_key(key);
            return false;
        });
        text_editor_->set_copy_callbacks(
            [weak](bool selected) {
                if (const auto self = weak.get())
                {
                    const auto generation = self->content_generation_;
                    self->DispatcherQueue().TryEnqueue([weak, generation, selected] {
                        if (const auto current = weak.get(); current && current->content_generation_ == generation)
                        {
                            current->TextSelectionCopyButton().Visibility(selected ? Visibility::Visible : Visibility::Collapsed);
                            current->queue_native_surface_occlusion_update();
                        }
                    });
                }
            },
            [weak] {
                if (const auto self = weak.get())
                {
                    const auto generation = self->content_generation_;
                    self->DispatcherQueue().TryEnqueue([weak, generation] {
                        if (const auto current = weak.get(); current && current->visible_ &&
                            current->content_generation_ == generation)
                            current->show_preview_message(glance::app::localize(L"TextSelectionCopied"),
                                InfoBarSeverity::Informational, true, 1600);
                    });
                }
            });
        update_text_editor_bounds();
        return true;
    }

    void MainWindow::update_text_editor_bounds() noexcept
    {
        if (text_editor_ == nullptr || !text_editor_->available())
        {
            return;
        }
        try
        {
            const auto xaml_root = TextEditorHost().XamlRoot();
            if (xaml_root == nullptr)
            {
                return;
            }
            const auto origin = TextEditorHost()
                .TransformToVisual(nullptr)
                .TransformPoint({ 0.0F, 0.0F });
            const double scale = xaml_root.RasterizationScale();
            text_editor_->set_bounds(
                static_cast<int>(std::lround(origin.X * scale)),
                static_cast<int>(std::lround(origin.Y * scale)),
                static_cast<int>(std::lround(TextEditorHost().ActualWidth() * scale)),
                static_cast<int>(std::lround(TextEditorHost().ActualHeight() * scale)));
            update_text_editor_occlusions();
        }
        catch (...)
        {
        }
    }

    void MainWindow::update_text_editor_occlusions() noexcept
    {
        if (text_editor_ == nullptr || !text_editor_->available())
        {
            return;
        }
        try
        {
            const auto xaml_root = TextEditorHost().XamlRoot();
            if (xaml_root == nullptr)
            {
                return;
            }
            const double scale = xaml_root.RasterizationScale();
            std::vector<glance::app::ScintillaTextView::Occlusion> rectangles;
            const auto append = [&](FrameworkElement const& element, int padding = 3, double radius = 0.0) {
                if (element.Visibility() != Visibility::Visible ||
                    element.ActualWidth() <= 0.0 ||
                    element.ActualHeight() <= 0.0)
                {
                    return;
                }
                const auto origin = element
                    .TransformToVisual(TextEditorHost())
                    .TransformPoint({ 0.0F, 0.0F });
                rectangles.push_back({ {
                    static_cast<LONG>(std::floor(origin.X * scale)) - padding,
                    static_cast<LONG>(std::floor(origin.Y * scale)) - padding,
                    static_cast<LONG>(std::ceil(
                        (origin.X + static_cast<float>(element.ActualWidth())) * scale)) + padding,
                    static_cast<LONG>(std::ceil(
                        (origin.Y + static_cast<float>(element.ActualHeight())) * scale)) + padding,
                }, static_cast<int>(std::lround(radius * scale)) });
            };
            if (!preview_notices_.empty()) append(PreviewNoticeStack());
            if (fullscreen_ && fullscreen_title_visible_)
            {
                append(PreviewTitleBar());
            }
            if (fullscreen_ && fullscreen_footer_visible_)
            {
                append(PreviewFooterBar());
            }
            append(TextFontSizeOverlay());
            append(TextSelectionCopyButton(), 0, TextSelectionCopyButton().CornerRadius().TopLeft);
            append(TextSearchPanel(), 0, 6);
            text_editor_->set_occlusions(rectangles);
        }
        catch (...)
        {
        }
    }

    void MainWindow::queue_native_surface_occlusion_update()
    {
        const auto weak = get_weak();
        static_cast<void>(DispatcherQueue().TryEnqueue(
            Microsoft::UI::Dispatching::DispatcherQueuePriority::Low,
            [weak] {
                if (const auto self = weak.get())
                {
                    self->update_text_editor_occlusions();
                    self->update_native_preview_occlusions();
                }
            }));
    }

    void MainWindow::update_text_editor_visibility() noexcept
    {
        if (text_editor_ == nullptr)
        {
            return;
        }
        const bool code_visible =
            visible_ &&
            IsWindowVisible(window_) &&
            !xaml_modal_overlay_active_ &&
            !text_loading_ &&
            !markdown_preview_ &&
            !json_tree_mode_ &&
            !csv_table_mode_ &&
            TextPanel().Visibility() == Visibility::Visible;
        text_editor_->set_visible(code_visible);
        if (!code_visible) TextSelectionCopyButton().Visibility(Visibility::Collapsed);
    }

    void MainWindow::TextSelectionCopyButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        if (text_editor_) text_editor_->copy_selection();
    }

    void MainWindow::apply_text_preferences()
    {
        const auto previous = text_preferences_;
        text_preferences_ = glance::app::load_text_preferences();
        line_numbers_visible_ = text_preferences_.line_numbers;
        if (csv_table_) csv_table_->set_preferences(text_preferences_);
        syntax_highlighting_ = text_preferences_.syntax_highlighting;
        word_wrap_ = text_preferences_.word_wrap;
        SyntaxHighlightButton().IsChecked(syntax_highlighting_);
        WordWrapButton().IsChecked(word_wrap_);
        update_text_layout();
        update_line_number_visibility();
        if (current_text_markdown_ && !current_text_has_more_ &&
            (previous.markdown_font_family != text_preferences_.markdown_font_family ||
             previous.markdown_font_size != text_preferences_.markdown_font_size ||
             previous.markdown_style != text_preferences_.markdown_style))
            render_markdown();
    }

    void MainWindow::apply_text_font_metrics()
    {
        if (csv_table_) csv_table_->set_preferences(text_preferences_);
        if (text_editor_ != nullptr)
        {
            text_editor_->set_preferences(
                text_preferences_,
                syntax_highlighting_,
                RootGrid().ActualTheme() == ElementTheme::Dark);
        }
    }

    void MainWindow::update_text_layout()
    {
        if (text_editor_ != nullptr)
        {
            text_editor_->set_preferences(
                text_preferences_,
                syntax_highlighting_,
                RootGrid().ActualTheme() == ElementTheme::Dark);
        }
        ensure_text_viewport_filled();
    }

    void MainWindow::adjust_text_font_size(int steps)
    {
        if (steps == 0)
        {
            return;
        }
        const double font_size = std::clamp(
            text_preferences_.font_size + steps,
            7.0,
            32.0);
        if (font_size != text_preferences_.font_size)
        {
            text_preferences_.font_size = font_size;
            glance::app::save_text_preferences(text_preferences_);
            apply_text_font_metrics();
        }
        show_text_font_size_overlay();
    }

    void MainWindow::ensure_text_viewport_filled()
    {
        if (csv_table_mode_ || text_chunk_loading_ ||
            !current_text_has_more_ ||
            current_text_reader_ == nullptr ||
            text_editor_ == nullptr ||
            !text_editor_->should_load_more())
        {
            return;
        }
        load_next_text_chunk_async(content_generation_);
    }

    void MainWindow::show_content_panel(glance::app::PreviewKind kind)
    {
        if (kind != glance::app::PreviewKind::generic) cancel_format_identification();
        const bool text = kind == glance::app::PreviewKind::text ||
            kind == glance::app::PreviewKind::markdown ||
            kind == glance::app::PreviewKind::web;
        const bool component_web =
            kind == glance::app::PreviewKind::web &&
            active_component_web_preview_ != nullptr;
        if ((!text || component_web) && TextSearchPanel().Visibility() == Visibility::Visible) close_text_search();
        GenericPanel().Visibility(kind == glance::app::PreviewKind::generic ? Visibility::Visible : Visibility::Collapsed);
        TextPanel().Visibility(text ? Visibility::Visible : Visibility::Collapsed);
        ImagePanel().Visibility(kind == glance::app::PreviewKind::image ? Visibility::Visible : Visibility::Collapsed);
        MediaPanel().Visibility(kind == glance::app::PreviewKind::media ? Visibility::Visible : Visibility::Collapsed);
        PdfPanel().Visibility(kind == glance::app::PreviewKind::document ? Visibility::Visible : Visibility::Collapsed);
        NativeDocumentPanel().Visibility(
            kind == glance::app::PreviewKind::native_document && !active_component_view_
                ? Visibility::Visible
                : Visibility::Collapsed);
        ComponentViewPresenter().Visibility(
            kind == glance::app::PreviewKind::native_document && active_component_view_
                ? Visibility::Visible
                : Visibility::Collapsed);
        ArchivePanel().Visibility(kind == glance::app::PreviewKind::archive ? Visibility::Visible : Visibility::Collapsed);
        ImageStatusControls().Visibility(
            kind == glance::app::PreviewKind::image ? Visibility::Visible : Visibility::Collapsed);
        GalleryModeButton().Visibility(
            gallery_source_available() &&
                    gallery_media_kind_ != glance::contracts::components::GalleryMediaKind::none
                ? Visibility::Visible
                : Visibility::Collapsed);
        GalleryModeButton().IsChecked(gallery_mode_ != GalleryMode::inactive);
        update_gallery_controls();
        TextStatusControls().Visibility(
            text && !component_web ? Visibility::Visible : Visibility::Collapsed);
        TextFindButton().Visibility(TextStatusControls().Visibility());
        LineNumbersButton().Visibility(
            text && !component_web && !json_tree_mode_ && !csv_table_mode_
                ? Visibility::Visible
                : Visibility::Collapsed);
        SyntaxHighlightButton().Visibility(
            text && !component_web && !json_tree_mode_ && !csv_table_mode_
                ? Visibility::Visible
                : Visibility::Collapsed);
        TextMonitorButton().Visibility(
            kind == glance::app::PreviewKind::text && !current_text_json_ && !current_text_csv_
                ? Visibility::Visible : Visibility::Collapsed);
        WordWrapButton().Visibility(
            text && !component_web && !json_tree_mode_ && !csv_table_mode_
                ? Visibility::Visible
                : Visibility::Collapsed);
        if (kind != glance::app::PreviewKind::generic)
        {
            GenericAdvancedInfoButton().Visibility(Visibility::Collapsed);
        }
        if (kind != glance::app::PreviewKind::image)
        {
            ImagePreview().Source(nullptr);
            image_metadata_.clear();
            image_metadata_json_.clear();
            image_metadata_visible_ = false;
            ImageExifButton().IsChecked(false);
            ImageMetadataOverlay().Visibility(Visibility::Collapsed);
        }
        if (kind != glance::app::PreviewKind::media)
        {
            stop_media_playback();
        }
        if (kind != glance::app::PreviewKind::document)
        {
            cancel_pdf_render();
            PdfPageImage().Source(nullptr);
            hide_password_prompt();
        }
        if (kind != glance::app::PreviewKind::native_document &&
            !(kind == glance::app::PreviewKind::media && native_media_active_) &&
            native_preview_surface_ != nullptr)
        {
            release_native_preview_surface();
        }
        if (kind != glance::app::PreviewKind::native_document && active_component_view_)
        {
            release_component_view();
        }
        if (!text)
        {
            reset_json_preview();
            reset_csv_preview();
            clear_web_view_content();
        }
        update_text_editor_visibility();
        rebuild_component_contributions();
    }

    void MainWindow::ApplyComponentSettings(std::wstring_view component_id)
    {
        if (!native_media_active_ || native_preview_surface_ == nullptr ||
            active_native_media_component_id_ != component_id)
        {
            return;
        }
        apply_native_media_component_settings_async(
            native_preview_surface_,
            active_native_media_component_id_,
            native_media_settings_generation_.fetch_add(
                1,
                std::memory_order_acq_rel) + 1);
    }

    void MainWindow::reset_component_hover_info() noexcept
    {
        if (component_hover_cancellation_ != nullptr)
        {
            component_hover_cancellation_->store(true, std::memory_order_release);
            component_hover_cancellation_.reset();
        }
        if (component_data_copy_cancellation_ != nullptr)
        {
            component_data_copy_cancellation_->store(true, std::memory_order_release);
            component_data_copy_cancellation_.reset();
        }
        active_component_hover_ = {};
        ComponentHoverInfoProgressRing().IsActive(false);
        ComponentHoverInfoProgressRing().Visibility(Visibility::Collapsed);
        ComponentHoverInfoText().Blocks().Clear();
        ComponentHoverInfoOverlay().Visibility(Visibility::Collapsed);
    }

    void MainWindow::rebuild_component_contributions()
    {
        reset_component_hover_info();
        component_hover_info_text_.clear();
        component_hover_cache_component_id_.clear();
        component_hover_cache_info_id_.clear();
        ComponentStatusControls().Children().Clear();
        if (current_index_ >= files_.size() || files_[current_index_].path.empty())
        {
            return;
        }

        using glance::contracts::components::PreviewContentFormat;
        using glance::contracts::components::PreviewContentKind;
        PreviewContentKind kind{ PreviewContentKind::none };
        PreviewContentFormat format{ PreviewContentFormat::none };
        switch (current_kind_)
        {
        case glance::app::PreviewKind::text:
            kind = PreviewContentKind::text;
            format = PreviewContentFormat::plain_text;
            break;
        case glance::app::PreviewKind::markdown:
            kind = PreviewContentKind::text;
            format = PreviewContentFormat::markdown;
            break;
        case glance::app::PreviewKind::image:
            kind = PreviewContentKind::image;
            format = PreviewContentFormat::image_file;
            break;
        case glance::app::PreviewKind::media:
            kind = PreviewContentKind::media;
            format = PreviewContentFormat::media_file;
            break;
        case glance::app::PreviewKind::document:
            kind = PreviewContentKind::document;
            format = PreviewContentFormat::pdf;
            break;
        case glance::app::PreviewKind::native_document:
            kind = PreviewContentKind::document;
            format = active_component_view_ ? PreviewContentFormat::component_view : PreviewContentFormat::native_surface;
            break;
        case glance::app::PreviewKind::web:
            kind = PreviewContentKind::web;
            format = PreviewContentFormat::html;
            break;
        case glance::app::PreviewKind::archive:
            kind = PreviewContentKind::directory;
            format = PreviewContentFormat::file_directory;
            break;
        default:
            return;
        }

        const auto shortcuts = glance::app::component_status_bar_shortcuts(
            files_[current_index_].path,
            kind,
            format,
            glance::app::current_ui_language());
        const auto style = Application::Current().Resources()
            .Lookup(box_value(L"IconToggleButtonStyle")).as<Style>();
        const auto weak = get_weak();
        for (const auto& shortcut : shortcuts)
        {
            Controls::Primitives::ToggleButton button;
            button.Style(style);
            Controls::FontIcon icon;
            icon.FontSize(14);
            icon.Glyph(std::wstring(
                1,
                static_cast<wchar_t>(shortcut.fluent_icon_glyph)));
            button.Content(icon);
            button.IsChecked(shortcut.initially_checked);
            ToolTipService::SetToolTip(button, box_value(shortcut.tooltip));
            button.Click([weak, shortcut](IInspectable const& sender, RoutedEventArgs const&) {
                if (const auto self = weak.get())
                {
                    self->activate_component_shortcut(
                        shortcut,
                        sender.as<Controls::Primitives::ToggleButton>());
                }
            });
            if (shortcut.supports_data_copy)
            {
                button.RightTapped(
                    [weak, shortcut, icon](
                        IInspectable const&,
                        RightTappedRoutedEventArgs const& args) {
                        args.Handled(true);
                        if (const auto self = weak.get())
                        {
                            self->copy_component_shortcut_data_async(shortcut, icon);
                        }
                    });
            }
            ComponentStatusControls().Children().Append(button);
        }
    }

    void MainWindow::activate_component_shortcut(
        const glance::app::ComponentStatusBarShortcut& shortcut,
        const Controls::Primitives::ToggleButton& button)
    {
        if (current_index_ >= files_.size())
        {
            button.IsChecked(false);
            return;
        }
        const bool requested_checked = button.IsChecked().Value();
        auto activation = glance::app::activate_component_status_bar_shortcut(
            shortcut,
            files_[current_index_].path,
            glance::app::current_ui_language(),
            requested_checked);
        if (activation.kind == glance::app::ComponentStatusBarActivationKind::request_dependency)
        {
            button.IsChecked(false);
            const auto weak = get_weak();
            const auto weak_button = make_weak(button);
            request_dependency(activation.dependency_id, [weak, weak_button, shortcut] {
                if (const auto self = weak.get())
                    if (const auto toggle = weak_button.get())
                    {
                        toggle.IsChecked(true);
                        self->activate_component_shortcut(shortcut, toggle);
                    }
            });
            return;
        }
        if (activation.kind == glance::app::ComponentStatusBarActivationKind::
                set_native_media_view_mode)
        {
            if (!native_media_active_ || native_preview_surface_ == nullptr)
            {
                button.IsChecked(!requested_checked);
                return;
            }
            send_native_media_control_async(
                native_preview_surface_,
                NativeMediaControl::view_mode,
                activation.checked ? 1 : 0);
            button.IsChecked(activation.checked);
            return;
        }
        if (activation.kind != glance::app::ComponentStatusBarActivationKind::toggle_hover_info ||
            !activation.checked)
        {
            button.IsChecked(false);
            reset_component_hover_info();
            return;
        }

        for (const auto& child : ComponentStatusControls().Children())
        {
            const auto toggle = child.try_as<Controls::Primitives::ToggleButton>();
            if (toggle != nullptr && toggle != button)
            {
                toggle.IsChecked(false);
            }
        }
        reset_component_hover_info();
        active_component_hover_ = activation;
        ComponentHoverInfoOverlay().Visibility(Visibility::Visible);
        if (component_hover_cache_component_id_ == activation.component_id &&
            component_hover_cache_info_id_ == activation.hover_info_id &&
            !component_hover_info_text_.empty())
        {
            set_information_panel_text(
                ComponentHoverInfoText(),
                component_hover_info_text_,
                true);
            return;
        }

        set_information_panel_text(
            ComponentHoverInfoText(),
            activation.loading_text,
            false);
        ComponentHoverInfoProgressRing().Visibility(Visibility::Visible);
        ComponentHoverInfoProgressRing().IsActive(true);
        const auto cancellation = std::make_shared<std::atomic_bool>(false);
        component_hover_cancellation_ = cancellation;
        load_component_hover_info_async(
            std::move(activation),
            files_[current_index_].path,
            content_generation_,
            std::move(cancellation));
    }

    fire_and_forget MainWindow::load_component_hover_info_async(
        glance::app::ComponentStatusBarActivation activation,
        std::wstring path,
        std::uint64_t generation,
        std::shared_ptr<std::atomic_bool> cancellation)
    {
        const auto lifetime = get_strong();
        const auto dispatcher = DispatcherQueue();
        const std::wstring language = glance::app::current_ui_language();
        co_await resume_background();
        auto text = glance::app::query_component_hover_info(
            activation,
            path,
            language,
            *cancellation);
        static_cast<void>(dispatcher.TryEnqueue(
            [lifetime,
             activation = std::move(activation),
             cancellation = std::move(cancellation),
             generation,
             text = std::move(text)]() mutable {
                if (generation != lifetime->content_generation_ ||
                    cancellation->load(std::memory_order_acquire) ||
                    lifetime->component_hover_cancellation_ != cancellation ||
                    lifetime->active_component_hover_.component_id != activation.component_id ||
                    lifetime->active_component_hover_.hover_info_id != activation.hover_info_id)
                {
                    return;
                }
                lifetime->component_hover_cancellation_.reset();
                lifetime->ComponentHoverInfoProgressRing().IsActive(false);
                lifetime->ComponentHoverInfoProgressRing().Visibility(Visibility::Collapsed);
                if (text.empty())
                {
                    lifetime->ComponentHoverInfoOverlay().Visibility(Visibility::Collapsed);
                    return;
                }
                lifetime->component_hover_info_text_ = text;
                lifetime->component_hover_cache_component_id_ = activation.component_id;
                lifetime->component_hover_cache_info_id_ = activation.hover_info_id;
                set_information_panel_text(
                    lifetime->ComponentHoverInfoText(),
                    lifetime->component_hover_info_text_,
                    true);
            }));
    }

    fire_and_forget MainWindow::copy_component_shortcut_data_async(
        glance::app::ComponentStatusBarShortcut shortcut,
        FontIcon feedback_icon)
    {
        if (!shortcut.supports_data_copy || current_index_ >= files_.size())
        {
            co_return;
        }
        if (component_data_copy_cancellation_ != nullptr)
        {
            component_data_copy_cancellation_->store(true, std::memory_order_release);
        }
        const auto lifetime = get_strong();
        const auto dispatcher = DispatcherQueue();
        const auto path = files_[current_index_].path;
        const auto generation = content_generation_;
        const auto cancellation = std::make_shared<std::atomic_bool>(false);
        component_data_copy_cancellation_ = cancellation;
        co_await resume_background();
        auto json = glance::app::query_component_status_bar_shortcut_data(
            shortcut,
            path,
            *cancellation);
        static_cast<void>(dispatcher.TryEnqueue(
            [lifetime,
             cancellation = std::move(cancellation),
             generation,
             feedback_icon = std::move(feedback_icon),
             json = std::move(json)]() mutable {
                if (generation != lifetime->content_generation_ ||
                    cancellation->load(std::memory_order_acquire) ||
                    lifetime->component_data_copy_cancellation_ != cancellation)
                {
                    return;
                }
                lifetime->component_data_copy_cancellation_.reset();
                lifetime->copy_text_to_clipboard(
                    json,
                    L"Copy component data",
                    feedback_icon);
            }));
    }

    void MainWindow::request_dependency(std::wstring id, std::function<void()> ready)
    {
        namespace dependencies = glance::app::dependencies;
        const auto generation = content_generation_;
        const auto weak = get_weak();
        const auto registered = dependencies::snapshot();
        const auto dependency = std::ranges::find(registered, id, [](const auto& item) { return item.definition.id; });
        if (dependency == registered.end()) return;
        const auto prompt_notice = show_preview_message(glance::app::localize_format(L"DependencyRequired", {dependency->definition.display_name}),
            InfoBarSeverity::Informational, false);
        Controls::Button download;
        download.IsTabStop(false);
        download.AllowFocusOnInteraction(false);
        download.Content(box_value(glance::app::localize(L"DependencyDownload")));
        download.Click([weak, generation, id, prompt_notice, ready = std::move(ready)](IInspectable const&, RoutedEventArgs const&) {
            const auto self = weak.get();
            if (!self || self->content_generation_ != generation) return;
            try
            {
                const auto task = dependencies::begin_install(id);
                self->set_preview_message_action(prompt_notice, nullptr);
                self->update_preview_message(prompt_notice, glance::app::localize(L"DependencyDownloading"));
                const auto notice = prompt_notice;
                const auto dispatcher = self->DispatcherQueue();
                std::weak_ptr<dependencies::Transfer> weak_task = task;
                const auto completed = std::make_shared<bool>(false);
                auto refresh = [weak, generation, notice, weak_task, ready, completed] {
                    const auto window = weak.get();
                    const auto active = weak_task.lock();
                    if (!window || !active || *completed || window->content_generation_ != generation) return;
                    const auto state = active->state();
                    if (state.complete)
                    {
                        *completed = true;
                        window->dismiss_preview_message(notice);
                        if (SUCCEEDED(state.error)) ready();
                        else window->show_preview_notice(L"DependencyFailed");
                    }
                    else window->update_preview_message(notice, glance::app::localize(
                        state.availability == glance::contracts::dependencies::Availability::installing ?
                        L"DependencyInstalling" : L"DependencyDownloading"));
                };
                task->subscribe([dispatcher, refresh] { dispatcher.TryEnqueue(refresh); });
                refresh();
            }
            catch (...)
            {
                self->dismiss_preview_message(prompt_notice);
                self->show_preview_notice(L"DependencyFailed");
            }
        });
        set_preview_message_action(prompt_notice, download);
    }

    void MainWindow::dismiss_preview_info_bar()
    {
        if (preview_notice_timer_) preview_notice_timer_.Stop();
        preview_notices_.clear();
        PreviewNoticeStack().Children().Clear();
        PreviewNoticeStack().MinHeight(0);
        text_error_notice_ = 0;
        component_refinement_notice_ = 0;
        queue_native_surface_occlusion_update();
    }

    void MainWindow::show_preview_notice(std::wstring resource_key)
    {
        const auto message = glance::app::localize(resource_key);
        show_preview_message(
            message,
            InfoBarSeverity::Informational,
            true, 2880, std::move(resource_key));
    }

    std::uint64_t MainWindow::show_preview_message(
        std::wstring message,
        InfoBarSeverity severity,
        bool auto_hide,
        std::uint32_t auto_hide_delay_ms,
        std::wstring resource_key,
        std::wstring title_key)
    {
        const auto now = std::chrono::steady_clock::now();
        auto expires = std::chrono::steady_clock::time_point::max();
        if (auto_hide)
        {
            expires = now + std::chrono::milliseconds(std::max<std::uint32_t>(1, auto_hide_delay_ms));
            for (const auto& notice : preview_notices_)
            {
                if (notice.expires != std::chrono::steady_clock::time_point::max() && !notice.hiding)
                    expires = std::max(expires, notice.expires + std::chrono::milliseconds(80));
            }
        }
        const auto id = ++preview_notice_sequence_;
        InfoBar bar;
        bar.Message(std::move(message));
        bar.Severity(severity);
        bar.IsClosable(!title_key.empty());
        bar.IsTabStop(false);
        bar.AllowFocusOnInteraction(false);
        bar.IsOpen(true);
        if (!title_key.empty()) bar.Title(glance::app::localize(title_key));
        const auto weak = get_weak();
        bar.Closing([weak, id](InfoBar const&, InfoBarClosingEventArgs const& args) {
            args.Cancel(true);
            if (const auto self = weak.get()) self->dismiss_preview_message(id);
        });
        bar.Loaded([](IInspectable const& sender, RoutedEventArgs const&) {
            std::vector<DependencyObject> pending{ sender.as<DependencyObject>() };
            while (!pending.empty())
            {
                const auto current = pending.back();
                pending.pop_back();
                if (const auto button = current.try_as<Controls::Primitives::ButtonBase>())
                {
                    button.IsTabStop(false);
                    button.AllowFocusOnInteraction(false);
                }
                for (int index = 0; index < Media::VisualTreeHelper::GetChildrenCount(current); ++index)
                    pending.push_back(Media::VisualTreeHelper::GetChild(current, index));
            }
        });
        bar.SizeChanged([weak](IInspectable const&, SizeChangedEventArgs const&) {
            if (const auto self = weak.get()) self->queue_native_surface_occlusion_update();
        });
        const auto visual = Microsoft::UI::Xaml::Hosting::ElementCompositionPreview::GetElementVisual(bar);
        const auto movement = visual.Compositor().CreateVector3KeyFrameAnimation();
        movement.Target(L"Offset");
        movement.Duration(std::chrono::milliseconds(180));
        movement.InsertExpressionKeyFrame(1.0F, L"this.FinalValue",
            visual.Compositor().CreateCubicBezierEasingFunction({ 0.16F, 1.0F }, { 0.30F, 1.0F }));
        const auto animations = visual.Compositor().CreateImplicitAnimationCollection();
        animations.Insert(L"Offset", movement);
        visual.ImplicitAnimations(animations);
        preview_notices_.push_back({ id, bar, std::move(resource_key), std::move(title_key), expires });
        PreviewNoticeStack().Children().Append(bar);
        animate_preview_info_bar(bar, true);
        preview_notice_animation_until_ = now + std::chrono::milliseconds(180);
        if (!preview_notice_timer_)
        {
            preview_notice_timer_ = DispatcherTimer();
            preview_notice_timer_.Interval(std::chrono::milliseconds(30));
            preview_notice_timer_.Tick([weak](IInspectable const&, IInspectable const&) {
                if (const auto self = weak.get()) self->update_preview_notices();
            });
        }
        preview_notice_timer_.Start();
        queue_native_surface_occlusion_update();
        return id;
    }

    void MainWindow::update_preview_message(std::uint64_t id, std::wstring message)
    {
        for (auto& notice : preview_notices_)
        {
            if (notice.id != id || notice.hiding) continue;
            notice.resource_key.clear();
            notice.bar.Message(std::move(message));
            queue_native_surface_occlusion_update();
            return;
        }
    }

    void MainWindow::set_preview_message_action(std::uint64_t id, Controls::Primitives::ButtonBase const& action)
    {
        for (const auto& notice : preview_notices_)
        {
            if (notice.id != id || notice.hiding) continue;
            notice.bar.ActionButton(action);
            queue_native_surface_occlusion_update();
            return;
        }
    }

    void MainWindow::dismiss_preview_message(std::uint64_t id)
    {
        for (auto& notice : preview_notices_)
        {
            if (notice.id != id || notice.hiding) continue;
            notice.hiding = true;
            notice.bar.IsHitTestVisible(false);
            notice.expires = std::chrono::steady_clock::now() + std::chrono::milliseconds(120);
            animate_preview_info_bar(notice.bar, false);
            preview_notice_timer_.Start();
            return;
        }
    }

    void MainWindow::update_preview_notices()
    {
        const auto now = std::chrono::steady_clock::now();
        for (std::size_t index = 0; index < preview_notices_.size();)
        {
            auto& notice = preview_notices_[index];
            if (now < notice.expires) { ++index; continue; }
            if (!notice.hiding)
            {
                dismiss_preview_message(notice.id);
                ++index;
                continue;
            }
            // Keep native surface occlusion over the moving cards until the animation ends.
            PreviewNoticeStack().MinHeight(std::max(PreviewNoticeStack().MinHeight(), PreviewNoticeStack().ActualHeight()));
            PreviewNoticeStack().Children().RemoveAt(static_cast<std::uint32_t>(index));
            preview_notices_.erase(preview_notices_.begin() + static_cast<std::ptrdiff_t>(index));
            preview_notice_animation_until_ = now + std::chrono::milliseconds(180);
        }
        if (now <= preview_notice_animation_until_) queue_native_surface_occlusion_update();
        else if (PreviewNoticeStack().MinHeight() > 0)
        {
            PreviewNoticeStack().MinHeight(0);
            queue_native_surface_occlusion_update();
        }
        const bool pending = std::ranges::any_of(preview_notices_, [](const auto& notice) {
            return notice.expires != std::chrono::steady_clock::time_point::max();
        });
        if (!pending && now >= preview_notice_animation_until_) preview_notice_timer_.Stop();
    }

    void MainWindow::animate_preview_info_bar(InfoBar const& bar, bool opening)
    {
        const auto visual = Microsoft::UI::Xaml::Hosting::ElementCompositionPreview::GetElementVisual(
            bar);
        const auto compositor = visual.Compositor();
        visual.StopAnimation(L"Opacity");
        visual.Opacity(opening ? 1.0F : 0.0F);

        const auto animation = compositor.CreateScalarKeyFrameAnimation();
        animation.Duration(opening
            ? std::chrono::milliseconds(140)
            : std::chrono::milliseconds(120));
        const auto easing = compositor.CreateCubicBezierEasingFunction(
            opening
                ? Windows::Foundation::Numerics::float2{ 0.16F, 1.0F }
                : Windows::Foundation::Numerics::float2{ 0.70F, 0.0F },
            opening
                ? Windows::Foundation::Numerics::float2{ 0.30F, 1.0F }
                : Windows::Foundation::Numerics::float2{ 0.84F, 0.0F });
        animation.InsertKeyFrame(0.0F, opening ? 0.0F : 1.0F);
        animation.InsertKeyFrame(1.0F, opening ? 1.0F : 0.0F, easing);
        visual.StartAnimation(L"Opacity", animation);
    }

    void MainWindow::show_text_preview_error(std::wstring message)
    {
        dismiss_preview_message(text_error_notice_);
        text_error_notice_ = show_preview_message(std::move(message), InfoBarSeverity::Error,
            false, 2880, {}, L"PreviewErrorInfoBar.Title");
    }

    void MainWindow::update_preview_mode_button()
    {
        const bool available =
            content_preview_kind_ != glance::app::PreviewKind::generic &&
            current_index_ < files_.size() &&
            !files_[current_index_].path.empty() &&
            !files_[current_index_].is_cloud_placeholder &&
            (files_[current_index_].attributes & FILE_ATTRIBUTE_DIRECTORY) == 0;
        PreviewModeButton().Visibility(available ? Visibility::Visible : Visibility::Collapsed);
        PreviewModeButton().IsChecked(available && basic_info_mode_);
        ToolTipService::SetToolTip(
            PreviewModeButton(),
            box_value(glance::app::localize(
                available && basic_info_mode_
                    ? L"PreviewModeShowContentTooltip"
                    : L"PreviewModeShowInfoTooltip")));
    }

    void MainWindow::show_provider_error(std::wstring message, std::uint64_t generation)
    {
        if (generation != content_generation_ || current_index_ >= files_.size())
        {
            return;
        }
        const auto previous_format_info = format_identification_information_;
        present_generic(files_[current_index_], true, true);
        if (!effective_extension_.empty())
        {
            cancel_format_identification();
            format_identification_information_ = previous_format_info;
            update_generic_information();
        }
        ErrorText().Text(std::move(message));
        ErrorText().Visibility(Visibility::Visible);
        reveal_deferred_preview();
    }

    void MainWindow::update_image_fit_surface()
    {
        const double viewport_width = std::max(1.0, ImagePanel().ActualWidth());
        const double viewport_height = std::max(1.0, ImagePanel().ActualHeight());
        ImageFitSurface().Width(viewport_width);
        ImageFitSurface().Height(viewport_height);

        if (image_pixel_width_ == 0 || image_pixel_height_ == 0)
        {
            return;
        }

        const bool swaps_dimensions =
            static_cast<int>(std::lround(image_rotation_)) % 180 != 0;
        const double rotated_width = swaps_dimensions ? image_pixel_height_ : image_pixel_width_;
        const double rotated_height = swaps_dimensions ? image_pixel_width_ : image_pixel_height_;
        const double fit_scale = std::min(
            viewport_width / rotated_width,
            viewport_height / rotated_height);
        ImagePreview().Width(std::max(1.0, image_pixel_width_ * fit_scale));
        ImagePreview().Height(std::max(1.0, image_pixel_height_ * fit_scale));
    }

    void MainWindow::fit_image_to_viewport()
    {
        ImageScroller().CancelDirectManipulations();
        ImageScroller().ReleasePointerCaptures();
        ImageZoomMapOverlay().ReleasePointerCaptures();
        image_panning_ = false;
        image_zoom_map_panning_ = false;
        update_image_fit_surface();
        static_cast<void>(ImageScroller().ChangeView(0.0, 0.0, 1.0F, true));
        update_image_zoom_map();
    }

    void MainWindow::update_image_zoom_map()
    {
        const double zoom = ImageScroller().ZoomFactor();
        if (!image_zoom_map_enabled_ ||
            current_kind_ != glance::app::PreviewKind::image ||
            ImagePreview().Source() == nullptr ||
            image_pixel_width_ == 0 ||
            image_pixel_height_ == 0 ||
            zoom <= 1.001)
        {
            ImageZoomMapOverlay().Visibility(Visibility::Collapsed);
            return;
        }

        constexpr double maximum_map_width = 180.0;
        constexpr double maximum_map_height = 120.0;
        const bool swaps_axes =
            static_cast<int>(std::lround(image_rotation_)) % 180 != 0;
        const double rotated_pixel_width = swaps_axes
            ? image_pixel_height_
            : image_pixel_width_;
        const double rotated_pixel_height = swaps_axes
            ? image_pixel_width_
            : image_pixel_height_;
        const double map_scale = std::min(
            maximum_map_width / rotated_pixel_width,
            maximum_map_height / rotated_pixel_height);
        const double mapped_width = rotated_pixel_width * map_scale;
        const double mapped_height = rotated_pixel_height * map_scale;
        const double image_width = swaps_axes ? mapped_height : mapped_width;
        const double image_height = swaps_axes ? mapped_width : mapped_height;
        const double image_left = (mapped_width - image_width) / 2.0;
        const double image_top = (mapped_height - image_height) / 2.0;

        ImageZoomMapOverlay().Width(mapped_width);
        ImageZoomMapOverlay().Height(mapped_height);
        ImageZoomMapCanvas().Width(mapped_width);
        ImageZoomMapCanvas().Height(mapped_height);
        ImageZoomMapViewportLayer().Width(mapped_width);
        ImageZoomMapViewportLayer().Height(mapped_height);

        const auto configure_map_image = [&](const Border& frame, const auto& transform) {
            frame.Width(image_width);
            frame.Height(image_height);
            Canvas::SetLeft(frame, image_left);
            Canvas::SetTop(frame, image_top);
            transform.Rotation(image_rotation_);
            transform.ScaleX(image_scale_x_);
            transform.ScaleY(image_scale_y_);
        };
        configure_map_image(ImageZoomMapBaseFrame(), ImageZoomMapBaseTransform());
        configure_map_image(ImageZoomMapViewportFrame(), ImageZoomMapViewportTransform());

        const double surface_width = ImageFitSurface().Width();
        const double surface_height = ImageFitSurface().Height();
        const double displayed_width = swaps_axes
            ? ImagePreview().Height()
            : ImagePreview().Width();
        const double displayed_height = swaps_axes
            ? ImagePreview().Width()
            : ImagePreview().Height();
        const double zoomed_image_left = (surface_width - displayed_width) * zoom / 2.0;
        const double zoomed_image_top = (surface_height - displayed_height) * zoom / 2.0;
        const double zoomed_image_width = displayed_width * zoom;
        const double zoomed_image_height = displayed_height * zoom;
        const double viewport_width = std::max(
            1.0,
            ImageScroller().ViewportWidth() > 0.0
                ? ImageScroller().ViewportWidth()
                : ImageScroller().ActualWidth());
        const double viewport_height = std::max(
            1.0,
            ImageScroller().ViewportHeight() > 0.0
                ? ImageScroller().ViewportHeight()
                : ImageScroller().ActualHeight());
        const double visible_left = std::clamp(
            (ImageScroller().HorizontalOffset() - zoomed_image_left) / zoomed_image_width,
            0.0,
            1.0);
        const double visible_top = std::clamp(
            (ImageScroller().VerticalOffset() - zoomed_image_top) / zoomed_image_height,
            0.0,
            1.0);
        const double visible_right = std::clamp(
            (ImageScroller().HorizontalOffset() + viewport_width - zoomed_image_left) /
                zoomed_image_width,
            0.0,
            1.0);
        const double visible_bottom = std::clamp(
            (ImageScroller().VerticalOffset() + viewport_height - zoomed_image_top) /
                zoomed_image_height,
            0.0,
            1.0);
        if (visible_right <= visible_left || visible_bottom <= visible_top)
        {
            ImageZoomMapOverlay().Visibility(Visibility::Collapsed);
            return;
        }

        const double viewport_left = visible_left * mapped_width;
        const double viewport_top = visible_top * mapped_height;
        const double viewport_map_width = (visible_right - visible_left) * mapped_width;
        const double viewport_map_height = (visible_bottom - visible_top) * mapped_height;
        ImageZoomMapViewportClip().Rect(Windows::Foundation::Rect{
            static_cast<float>(viewport_left),
            static_cast<float>(viewport_top),
            static_cast<float>(viewport_map_width),
            static_cast<float>(viewport_map_height) });
        ImageZoomMapViewportBorder().Width(viewport_map_width);
        ImageZoomMapViewportBorder().Height(viewport_map_height);
        Canvas::SetLeft(ImageZoomMapViewportBorder(), viewport_left);
        Canvas::SetTop(ImageZoomMapViewportBorder(), viewport_top);
        ImageZoomMapOverlay().Visibility(Visibility::Visible);
    }

    void MainWindow::move_image_viewport_from_zoom_map(Windows::Foundation::Point position)
    {
        const double map_width = ImageZoomMapCanvas().ActualWidth();
        const double map_height = ImageZoomMapCanvas().ActualHeight();
        if (map_width <= 0.0 || map_height <= 0.0)
        {
            return;
        }

        const double zoom = ImageScroller().ZoomFactor();
        const bool swaps_axes =
            static_cast<int>(std::lround(image_rotation_)) % 180 != 0;
        const double displayed_width = swaps_axes
            ? ImagePreview().Height()
            : ImagePreview().Width();
        const double displayed_height = swaps_axes
            ? ImagePreview().Width()
            : ImagePreview().Height();
        const double zoomed_image_left =
            (ImageFitSurface().Width() - displayed_width) * zoom / 2.0;
        const double zoomed_image_top =
            (ImageFitSurface().Height() - displayed_height) * zoom / 2.0;
        const double viewport_width = std::max(
            1.0,
            ImageScroller().ViewportWidth() > 0.0
                ? ImageScroller().ViewportWidth()
                : ImageScroller().ActualWidth());
        const double viewport_height = std::max(
            1.0,
            ImageScroller().ViewportHeight() > 0.0
                ? ImageScroller().ViewportHeight()
                : ImageScroller().ActualHeight());
        const double horizontal = zoomed_image_left +
            std::clamp(static_cast<double>(position.X) / map_width, 0.0, 1.0) *
                displayed_width * zoom -
            viewport_width / 2.0;
        const double vertical = zoomed_image_top +
            std::clamp(static_cast<double>(position.Y) / map_height, 0.0, 1.0) *
                displayed_height * zoom -
            viewport_height / 2.0;
        static_cast<void>(ImageScroller().ChangeView(
            std::max(0.0, horizontal),
            std::max(0.0, vertical),
            nullptr,
            true));
    }

    void MainWindow::update_pdf_fit_surface()
    {
        PdfFitSurface().Width(std::max(1.0, PdfScroller().ActualWidth()));
        PdfFitSurface().Height(std::max(1.0, PdfScroller().ActualHeight()));
    }

    void MainWindow::TopmostButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        const bool was_topmost = topmost_;
        topmost_ = TopmostButton().IsChecked().Value();
        set_topmost(topmost_);
        update_state();
        const auto preferences = glance::app::load_window_preferences();
        if (!was_topmost && topmost_ && preferences.auto_fit_media && preferences.pause_auto_fit_when_topmost)
        {
            show_preview_notice(L"AutoFitPausedNotice");
        }
    }

    void MainWindow::PreviewModeButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        if (content_preview_kind_ == glance::app::PreviewKind::generic ||
            current_index_ >= files_.size())
        {
            basic_info_mode_ = false;
            update_preview_mode_button();
            return;
        }

        const auto& file = files_[current_index_];
        if (file.path.empty() || file.is_cloud_placeholder ||
            (file.attributes & FILE_ATTRIBUTE_DIRECTORY) != 0)
        {
            basic_info_mode_ = false;
            update_preview_mode_button();
            return;
        }

        basic_info_mode_ = PreviewModeButton().IsChecked().Value();
        update_preview_mode_button();
        if (!basic_info_mode_)
        {
            present_file(current_index_);
            return;
        }

        ++content_generation_;
        dismiss_preview_info_bar();
        present_generic(file, false, true);
    }

    void MainWindow::FullscreenButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        set_fullscreen(!fullscreen_);
    }

    void MainWindow::ClosePreviewButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        if (detached_)
        {
            stop_detached_focus_monitor();
            clear_preview_content();
            Close();
            return;
        }
        pinned_ = false;
        topmost_ = false;
        PinButton().IsChecked(false);
        TopmostButton().IsChecked(false);
        set_topmost(false);
        HidePreview();
    }

    void MainWindow::BackButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        static_cast<void>(NavigateBack());
    }

    void MainWindow::set_markdown_preview_mode(bool preview)
    {
        if (preview) close_text_search();
        markdown_preview_ = preview;
        MarkdownPreviewButton().IsChecked(preview);
        MarkdownCodeButton().IsChecked(!preview);
        MarkdownPreviewButton().FontWeight(preview ? Windows::UI::Text::FontWeights::SemiBold() : Windows::UI::Text::FontWeights::Normal());
        MarkdownCodeButton().FontWeight(preview ? Windows::UI::Text::FontWeights::Normal() : Windows::UI::Text::FontWeights::SemiBold());
        WebPreviewHost().Visibility(
            preview && web_navigation_generation_ == content_generation_
                ? Visibility::Visible : Visibility::Collapsed);
        update_text_editor_visibility();
        update_web_view_idle_state();
        if (!preview) reveal_deferred_preview();
    }

    void MainWindow::MarkdownPreviewButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        if (!web_preview_available_)
        {
            set_markdown_preview_mode(false);
            return;
        }
        set_markdown_preview_mode(true);
        if (current_text_markdown_ && !current_text_has_more_)
        {
            if (web_view_ready_)
            {
                render_markdown();
            }
            else
            {
                initialize_markdown_web_view_async(content_generation_);
            }
        }
        else if (web_preview_ == nullptr && current_text_web_ && !current_text_path_.empty())
        {
            render_web_document_async(current_text_path_, content_generation_);
        }
    }

    void MainWindow::MarkdownCodeButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        set_markdown_preview_mode(false);
    }

    void MainWindow::set_json_tree_mode(bool tree)
    {
        const bool searching = TextSearchPanel().Visibility() == Visibility::Visible;
        json_tree_mode_ = current_text_json_ && json_tree_available_ && tree;
        JsonTreeButton().IsChecked(json_tree_mode_);
        JsonRawButton().IsChecked(current_text_json_ && !json_tree_mode_);
        JsonTreeButton().FontWeight(
            json_tree_mode_
                ? Windows::UI::Text::FontWeights::SemiBold()
                : Windows::UI::Text::FontWeights::Normal());
        JsonRawButton().FontWeight(
            json_tree_mode_
                ? Windows::UI::Text::FontWeights::Normal()
                : Windows::UI::Text::FontWeights::SemiBold());
        JsonTreeHost().Visibility(
            json_tree_mode_ ? Visibility::Visible : Visibility::Collapsed);
        TextLoadingOverlay().Visibility(
            text_loading_ && !json_tree_mode_
                ? Visibility::Visible
                : Visibility::Collapsed);
        update_text_mode_controls();
        update_text_editor_visibility();
        if (searching) open_text_search();
    }

    void MainWindow::JsonTreeButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        set_json_tree_mode(true);
    }

    void MainWindow::JsonRawButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        set_json_tree_mode(false);
    }

    void MainWindow::JsonDepthButton_Click(
        IInspectable const& sender,
        RoutedEventArgs const&)
    {
        const auto button = sender.try_as<Button>();
        if (!button)
        {
            return;
        }
        const auto tag = unbox_value_or<hstring>(button.Tag(), {});
        if (tag == L"all")
        {
            apply_json_depth_command(json_all_depth);
            return;
        }
        const auto depth = parse_u64(tag);
        if (depth.has_value() && *depth >= 1 && *depth <= 5)
        {
            apply_json_depth_command(static_cast<std::uint32_t>(*depth));
        }
    }

    void MainWindow::JsonTreeList_ItemClick(
        IInspectable const&,
        ItemClickEventArgs const& args)
    {
        const auto row_id = unbox_value_or<std::uint64_t>(
            args.ClickedItem(),
            std::numeric_limits<std::uint64_t>::max());
        if ((row_id & json_sentinel_mask) != 0)
        {
            request_more_json_children(
                static_cast<std::size_t>(row_id & ~json_sentinel_mask));
            return;
        }
        const auto node_id = static_cast<std::size_t>(row_id);
        if (node_id >= json_nodes_.size() ||
            !json_container(json_nodes_[node_id].kind))
        {
            return;
        }
        if (node_id == 0)
        {
            return;
        }
        cancel_json_depth_command();
        if (json_expanded_nodes_.contains(node_id))
        {
            json_expanded_nodes_.erase(node_id);
        }
        else
        {
            json_expanded_nodes_.insert(node_id);
            json_visible_child_counts_[node_id] = json_preloaded_child_count;
        }
        search_expanded_json_nodes_.erase(node_id);
        sync_json_projection(true);
    }

    void MainWindow::JsonTreeList_ContainerContentChanging(
        ListViewBase const&,
        ContainerContentChangingEventArgs const& args)
    {
        const auto container = args.ItemContainer().try_as<ListViewItem>();
        if (!container)
        {
            return;
        }
        if (args.InRecycleQueue())
        {
            Microsoft::UI::Xaml::Hosting::ElementCompositionPreview::SetIsTranslationEnabled(
                container,
                true);
            const auto visual = Microsoft::UI::Xaml::Hosting::ElementCompositionPreview::GetElementVisual(
                container);
            visual.StopAnimation(L"Opacity");
            visual.StopAnimation(L"Translation.Y");
            visual.Opacity(1.0F);
            visual.Properties().InsertVector3(
                L"Translation",
                Windows::Foundation::Numerics::float3{});
            if (const auto row = container.ContentTemplateRoot().try_as<Grid>())
            {
                row.Tag(nullptr);
                ToolTipService::SetToolTip(row, nullptr);
                row.Children().Clear();
                row.ColumnDefinitions().Clear();
            }
            return;
        }
        const auto row_id = unbox_value_or<std::uint64_t>(
            args.Item(),
            std::numeric_limits<std::uint64_t>::max());
        render_json_row(container, row_id);
        args.Handled(true);
        if ((row_id & json_sentinel_mask) != 0)
        {
            request_more_json_children(
                static_cast<std::size_t>(row_id & ~json_sentinel_mask));
        }
    }

    void MainWindow::update_json_row_tooltip(FrameworkElement const& row)
    {
        if (!row)
        {
            return;
        }
        const auto row_id = unbox_value_or<std::uint64_t>(
            row.Tag(), std::numeric_limits<std::uint64_t>::max());
        if ((row_id & json_sentinel_mask) != 0 || row_id >= json_nodes_.size())
        {
            return;
        }
        std::vector<std::size_t> ancestors;
        auto node_id = static_cast<std::size_t>(row_id);
        while (json_nodes_[node_id].parent_id != glance::app::json_no_parent)
        {
            const auto parent_id = json_nodes_[node_id].parent_id;
            // Parser nodes are appended after their parents.
            if (parent_id >= node_id)
            {
                return;
            }
            ancestors.push_back(node_id);
            node_id = parent_id;
        }
        std::wstring path;
        for (auto iterator = ancestors.rbegin(); iterator != ancestors.rend(); ++iterator)
        {
            const auto& node = json_nodes_[*iterator];
            if (json_nodes_[node.parent_id].kind == glance::app::JsonNodeKind::array)
            {
                path += L"[" + node.key + L"]";
                continue;
            }
            const auto identifier_start = [](wchar_t value) {
                return (value >= L'a' && value <= L'z') ||
                    (value >= L'A' && value <= L'Z') || value == L'_' || value == L'$';
            };
            const bool identifier = !node.key.empty() && identifier_start(node.key.front()) &&
                std::all_of(node.key.begin(), node.key.end(), [&](wchar_t value) {
                    return identifier_start(value) || (value >= L'0' && value <= L'9');
                });
            if (identifier)
            {
                if (!path.empty()) { path += L"."; }
                path += node.key;
            }
            else
            {
                path += L"[";
                append_json_string(path, node.key);
                path += L"]";
            }
        }
        if (!path.empty()) { ToolTipService::SetToolTip(row, box_value(path)); }
    }

    void MainWindow::JsonTreeRow_PointerPressed(
        IInspectable const& sender,
        PointerRoutedEventArgs const& args)
    {
        const auto row = sender.try_as<FrameworkElement>();
        if (row == nullptr ||
            !args.GetCurrentPoint(row).Properties().IsMiddleButtonPressed())
        {
            return;
        }

        const auto row_id = unbox_value_or<std::uint64_t>(
            row.Tag(),
            std::numeric_limits<std::uint64_t>::max());
        if ((row_id & json_sentinel_mask) != 0 || row_id >= json_nodes_.size())
        {
            return;
        }
        args.Handled(true);
        glance::contracts::log_event(
            L"JSON node copy requested: node=" + std::to_wstring(row_id));
        copy_json_node(static_cast<std::size_t>(row_id));
    }

    void MainWindow::copy_json_node(std::size_t node_id)
    {
        try
        {
            if (node_id >= json_nodes_.size())
            {
                return;
            }

            std::wstring json;
            const auto& node = json_nodes_[node_id];
            const bool object_property =
                node.parent_id < json_nodes_.size() &&
                json_nodes_[node.parent_id].kind == glance::app::JsonNodeKind::object;
            bool complete{};
            if (object_property)
            {
                json = L"{\n  ";
                append_json_string(json, node.key);
                json += L": ";
                complete = append_serialized_json_node(
                    json,
                    json_nodes_,
                    json_children_,
                    node_id,
                    1,
                    false);
                if (complete)
                {
                    json += L"\n}";
                }
            }
            else
            {
                complete = append_serialized_json_node(
                    json,
                    json_nodes_,
                    json_children_,
                    node_id,
                    0,
                    current_text_json_lines_ && json_parse_complete_ && node_id == 0);
            }

            if (!complete)
            {
                show_preview_message(
                    glance::app::localize(L"JsonNodeCopyUnavailable"),
                    InfoBarSeverity::Warning,
                    true,
                    2200);
                return;
            }

            Windows::ApplicationModel::DataTransfer::DataPackage package;
            package.SetText(json);
            Windows::ApplicationModel::DataTransfer::Clipboard::SetContent(package);
            Windows::ApplicationModel::DataTransfer::Clipboard::Flush();
            glance::contracts::log_event(
                L"JSON node copied: node=" + std::to_wstring(node_id) +
                L", characters=" + std::to_wstring(json.size()));
            show_preview_message(
                glance::app::localize(L"JsonNodeCopied"),
                InfoBarSeverity::Informational,
                true,
                1600);
        }
        catch (const hresult_error& error)
        {
            glance::contracts::log_event(
                L"Copy JSON node failed: " + std::wstring(error.message()));
            show_preview_message(
                glance::app::localize(L"JsonNodeCopyFailed"),
                InfoBarSeverity::Error,
                true,
                2200);
        }
        catch (...)
        {
            glance::contracts::log_event(L"Copy JSON node failed");
            show_preview_message(
                glance::app::localize(L"JsonNodeCopyFailed"),
                InfoBarSeverity::Error,
                true,
                2200);
        }
    }

    void MainWindow::render_json_row(
        const ListViewItem& container,
        std::uint64_t row_id)
    {
        const auto row = container.ContentTemplateRoot().try_as<Grid>();
        if (!row)
        {
            return;
        }
        row.Tag(box_value(row_id));
        ToolTipService::SetToolTip(row, nullptr);
        update_json_row_tooltip(row);
        row.Children().Clear();
        row.ColumnDefinitions().Clear();
        row.MinHeight(30.0);
        row.ColumnSpacing(6.0);
        ColumnDefinition icon_column;
        icon_column.Width(GridLength{ 18.0, GridUnitType::Pixel });
        row.ColumnDefinitions().Append(icon_column);
        ColumnDefinition key_column;
        key_column.Width(GridLengthHelper::Auto());
        row.ColumnDefinitions().Append(key_column);
        ColumnDefinition value_column;
        value_column.Width(GridLength{ 1.0, GridUnitType::Star });
        row.ColumnDefinitions().Append(value_column);

        if ((row_id & json_sentinel_mask) != 0)
        {
            const auto parent_id = static_cast<std::size_t>(
                row_id & ~json_sentinel_mask);
            const auto depth = parent_id < json_nodes_.size()
                ? json_nodes_[parent_id].depth + 1
                : 0;
            row.Margin(Thickness{ 10.0 + depth * 18.0, 0.0, 8.0, 0.0 });
            ProgressRing progress;
            progress.Width(14.0);
            progress.Height(14.0);
            progress.IsActive(true);
            progress.VerticalAlignment(VerticalAlignment::Center);
            Grid::SetColumn(progress, 0);
            row.Children().Append(progress);
            TextBlock loading;
            loading.Text(glance::app::localize(L"JsonParsingText"));
            loading.Foreground(
                Application::Current().Resources().Lookup(
                    box_value(L"TextFillColorSecondaryBrush"))
                    .as<Media::Brush>());
            loading.FontSize(std::max(10.0, text_preferences_.font_size));
            loading.VerticalAlignment(VerticalAlignment::Center);
            Grid::SetColumn(loading, 1);
            Grid::SetColumnSpan(loading, 2);
            row.Children().Append(loading);
            return;
        }

        const auto node_id = static_cast<std::size_t>(row_id);
        if (node_id >= json_nodes_.size())
        {
            return;
        }
        const auto& node = json_nodes_[node_id];
        row.Margin(Thickness{ 10.0 + node.depth * 18.0, 0.0, 8.0, 0.0 });
        const bool container_node = json_container(node.kind);
        FontIcon chevron;
        chevron.FontFamily(Media::FontFamily(L"Segoe Fluent Icons"));
        chevron.FontSize(10.0);
        chevron.Glyph(
            json_expanded_nodes_.contains(node_id)
                ? L"\xE70D"
                : L"\xE76C");
        chevron.Opacity(container_node ? 0.82 : 0.0);
        chevron.VerticalAlignment(VerticalAlignment::Center);
        Grid::SetColumn(chevron, 0);
        row.Children().Append(chevron);

        const bool array_child = node.parent_id < json_nodes_.size() &&
            json_nodes_[node.parent_id].kind == glance::app::JsonNodeKind::array;
        std::wstring key_text;
        if (!node.key.empty())
        {
            const auto display_key = json_preview_text(node.key);
            key_text = array_child
                ? L"[" + display_key + L"]"
                : display_key + L":";
        }
        TextBlock key;
        key.Text(key_text);
        key.MaxWidth(280.0);
        key.FontFamily(Media::FontFamily(text_preferences_.font_family));
        key.FontSize(std::max(10.0, text_preferences_.font_size));
        key.FontWeight(Windows::UI::Text::FontWeights::SemiBold());
        key.TextTrimming(TextTrimming::CharacterEllipsis);
        key.VerticalAlignment(VerticalAlignment::Center);

        const bool dark = RootGrid().ActualTheme() == ElementTheme::Dark;
        const auto& palette = glance::app::syntax_theme_palette(
            text_preferences_.syntax_theme,
            dark);
        key.Foreground(Media::SolidColorBrush(json_color(palette.attribute)));
        Grid::SetColumn(key, 1);
        row.Children().Append(key);

        std::wstring value_text;
        std::uint32_t value_color = palette.foreground;
        switch (node.kind)
        {
        case glance::app::JsonNodeKind::object:
            value_text = glance::app::localize_format(
                L"JsonObjectSummaryFormat",
                { std::to_wstring(node.child_count) });
            break;
        case glance::app::JsonNodeKind::array:
            value_text = glance::app::localize_format(
                L"JsonArraySummaryFormat",
                { std::to_wstring(node.child_count) });
            break;
        case glance::app::JsonNodeKind::string:
            value_text = json_scalar_text(node);
            value_color = palette.string;
            break;
        case glance::app::JsonNodeKind::number:
            value_text = json_preview_text(node.value);
            value_color = palette.number;
            break;
        case glance::app::JsonNodeKind::boolean:
        case glance::app::JsonNodeKind::null_value:
            value_text = node.value;
            value_color = palette.keyword;
            break;
        case glance::app::JsonNodeKind::error:
            value_text = glance::app::localize_format(
                L"JsonInvalidRecordFormat",
                { node.value });
            value_color = palette.error;
            break;
        default:
            value_text = glance::app::localize(L"JsonPendingValue");
            value_color = palette.comment;
            break;
        }
        TextBlock value;
        value.Text(value_text);
        value.FontFamily(Media::FontFamily(text_preferences_.font_family));
        value.FontSize(std::max(10.0, text_preferences_.font_size));
        value.Foreground(Media::SolidColorBrush(json_color(value_color)));
        value.TextTrimming(TextTrimming::CharacterEllipsis);
        value.TextWrapping(TextWrapping::NoWrap);
        value.VerticalAlignment(VerticalAlignment::Center);
        if (const auto found = text_search_json_fields_.find(node_id); found != text_search_json_fields_.end())
        {
            const auto highlight = [&](const TextBlock& block, bool key_field) {
                const bool current = text_search_index_ < text_search_hits_.size() &&
                    text_search_hits_[text_search_index_].node_id == node_id &&
                    text_search_hits_[text_search_index_].key == key_field;
                TextHighlighter marker;
                marker.Background(Media::SolidColorBrush(Windows::UI::Color{
                    static_cast<std::uint8_t>(current ? 255 : 90), 210, 145, 20}));
                if (current) marker.Foreground(Media::SolidColorBrush(Windows::UI::Color{255, 0, 0, 0}));
                marker.Ranges().Append(TextRange{0, static_cast<std::int32_t>(block.Text().size())});
                block.TextHighlighters().Append(marker);
            };
            if (found->second & 1) highlight(key, true);
            if (found->second & 2) highlight(value, false);
        }
        Grid::SetColumn(value, 2);
        row.Children().Append(value);
        animate_json_row(container, row_id);
    }

    void MainWindow::animate_json_row(
        const ListViewItem& container,
        std::uint64_t row_id)
    {
        if (json_animating_rows_.erase(row_id) == 0)
        {
            return;
        }

        Microsoft::UI::Xaml::Hosting::ElementCompositionPreview::SetIsTranslationEnabled(
            container,
            true);
        const auto visual = Microsoft::UI::Xaml::Hosting::ElementCompositionPreview::GetElementVisual(
            container);
        const auto compositor = visual.Compositor();
        visual.StopAnimation(L"Opacity");
        visual.StopAnimation(L"Translation.Y");
        visual.Opacity(0.0F);
        visual.Properties().InsertVector3(
            L"Translation",
            Windows::Foundation::Numerics::float3{ 0.0F, 4.0F, 0.0F });

        const auto easing = compositor.CreateCubicBezierEasingFunction(
            Windows::Foundation::Numerics::float2{ 0.16F, 1.0F },
            Windows::Foundation::Numerics::float2{ 0.30F, 1.0F });
        const auto opacity = compositor.CreateScalarKeyFrameAnimation();
        opacity.Duration(json_row_animation_duration);
        opacity.InsertKeyFrame(0.0F, 0.0F);
        opacity.InsertKeyFrame(1.0F, 1.0F, easing);
        visual.StartAnimation(L"Opacity", opacity);

        const auto translation = compositor.CreateScalarKeyFrameAnimation();
        translation.Duration(json_row_animation_duration);
        translation.InsertKeyFrame(0.0F, 4.0F);
        translation.InsertKeyFrame(1.0F, 0.0F, easing);
        visual.StartAnimation(L"Translation.Y", translation);
    }

    void MainWindow::refresh_realized_json_rows()
    {
        for (std::size_t index = 0;
             index < json_visible_rows_.size();
             ++index)
        {
            const auto container = JsonTreeList()
                .ContainerFromIndex(static_cast<int>(index))
                .try_as<ListViewItem>();
            if (container)
            {
                render_json_row(container, json_visible_rows_[index]);
            }
        }
    }

    void MainWindow::update_text_mode_controls()
    {
        const bool text = current_kind_ == glance::app::PreviewKind::text ||
            current_kind_ == glance::app::PreviewKind::markdown ||
            current_kind_ == glance::app::PreviewKind::web;
        const bool component_web =
            current_kind_ == glance::app::PreviewKind::web &&
            active_component_web_preview_ != nullptr;
        const auto raw_visibility =
            text && !component_web && !json_tree_mode_ && !csv_table_mode_
                ? Visibility::Visible
                : Visibility::Collapsed;
        LineNumbersButton().Visibility(raw_visibility);
        SyntaxHighlightButton().Visibility(raw_visibility);
        WordWrapButton().Visibility(raw_visibility);
        CsvModeButtons().Visibility(current_text_csv_ ? Visibility::Visible : Visibility::Collapsed);
        JsonModeButtons().Visibility(
            current_text_json_ ? Visibility::Visible : Visibility::Collapsed);
    }

    void MainWindow::update_line_number_visibility()
    {
        if (text_editor_ != nullptr)
        {
            text_editor_->set_line_numbers(line_numbers_visible_);
        }
        LineNumbersButton().IsEnabled(true);
        LineNumbersButton().IsChecked(line_numbers_visible_);
        ToolTipService::SetToolTip(
            LineNumbersButton(),
            box_value(glance::app::localize(L"LineNumbersTooltip")));
    }

    void MainWindow::LineNumbersButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        line_numbers_visible_ = LineNumbersButton().IsChecked().Value();
        text_preferences_.line_numbers = line_numbers_visible_;
        glance::app::save_text_preferences(text_preferences_);
        update_line_number_visibility();
    }

    void MainWindow::SyntaxHighlightButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        syntax_highlighting_ = SyntaxHighlightButton().IsChecked().Value();
        text_preferences_.syntax_highlighting = syntax_highlighting_;
        glance::app::save_text_preferences(text_preferences_);
        if (text_editor_ != nullptr)
        {
            text_editor_->set_syntax_highlighting(syntax_highlighting_);
        }
    }

    void MainWindow::WordWrapButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        word_wrap_ = WordWrapButton().IsChecked().Value();
        text_preferences_.word_wrap = word_wrap_;
        glance::app::save_text_preferences(text_preferences_);
        update_text_layout();
    }

    void MainWindow::TextMonitorButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        text_monitor_enabled_ = TextMonitorButton().IsChecked().Value();
        ++text_monitor_epoch_;
        text_refresh_requested_ = text_monitor_enabled_;
        stop_text_monitor();
        show_preview_notice(text_monitor_enabled_ ? L"TextMonitorEnabledNotice" : L"TextMonitorPausedNotice");
        if (text_monitor_enabled_) refresh_monitored_text_async();
    }

    void MainWindow::TextMonitorButton_RightTapped(IInspectable const&, RightTappedRoutedEventArgs const& args)
    {
        args.Handled(true);
        text_refresh_requested_ = true;
        refresh_monitored_text_async();
    }

    void MainWindow::ArchiveHeaderButton_Click(IInspectable const& sender, RoutedEventArgs const&)
    {
        if (!archive_preview_is_directory_)
        {
            return;
        }

        const auto button = sender.try_as<Button>();
        const auto tag = button != nullptr
            ? unbox_value_or<hstring>(button.Tag(), L"")
            : hstring{};
        auto field = glance::app::FolderSortField::name;
        if (tag == L"type")
        {
            field = glance::app::FolderSortField::type;
        }
        else if (tag == L"modified")
        {
            field = glance::app::FolderSortField::modified_time;
        }
        else if (tag == L"size")
        {
            field = glance::app::FolderSortField::size;
        }

        if (folder_preview_preferences_.sort_field == field)
        {
            folder_preview_preferences_.ascending = !folder_preview_preferences_.ascending;
        }
        else
        {
            folder_preview_preferences_.sort_field = field;
            folder_preview_preferences_.ascending = true;
        }
        glance::app::save_folder_preview_preferences(folder_preview_preferences_);
        update_archive_header_state();

        if (archive_render_state_ == nullptr)
        {
            return;
        }

        const auto* selected = selected_folder_entry();
        pending_folder_selection_path_ = selected ? selected->path : std::wstring{};
        pending_folder_scroll_offset_valid_ = false;
        auto preview = std::move(archive_render_state_->preview);
        archive_render_state_.reset();
        ArchiveEntryTree().RootNodes().Clear();
        FolderEntryList().Items().Clear();
        ArchiveStatusText().Text(glance::app::localize(L"LoadingFolder"));
        apply_archive_preview(std::move(preview), content_generation_);
    }

    void MainWindow::FolderEntryList_DoubleTapped(
        IInspectable const&,
        DoubleTappedRoutedEventArgs const& args)
    {
        if (!archive_preview_is_directory_ || !archive_render_state_) return;
        auto source = args.OriginalSource().try_as<DependencyObject>();
        while (source && !source.try_as<ListViewItem>() && source != FolderEntryList())
            source = Media::VisualTreeHelper::GetParent(source);
        const auto container = source.try_as<ListViewItem>();
        const int index = container ? FolderEntryList().IndexFromContainer(container) : -1;
        if (index >= 0 && static_cast<std::size_t>(index) < archive_render_state_->preview.entries.size() &&
            activate_folder_entry(archive_render_state_->preview.entries[static_cast<std::size_t>(index)]))
        {
            args.Handled(true);
        }
    }

    void MainWindow::PreviewContentHost_DoubleTapped(
        IInspectable const&,
        DoubleTappedRoutedEventArgs const& args)
    {
        if (!std::exchange(fullscreen_fast_double_tap_, false)) return;
        if (!glance::app::should_handle_xaml_fullscreen_double_tap(
                args.Handled(),
                WebPreviewHost().Visibility() == Visibility::Visible,
                is_interactive_preview_source(args.OriginalSource())))
        {
            return;
        }
        if (handle_preview_content_double_click())
        {
            args.Handled(true);
        }
    }

    void MainWindow::EncodingOption_Click(IInspectable const& sender, RoutedEventArgs const&)
    {
        const auto option = sender.try_as<MenuFlyoutItem>();
        if (!option || current_text_path_.empty())
        {
            return;
        }

        const auto selected = static_cast<glance::app::TextEncoding>(
            unbox_value_or<std::int32_t>(option.Tag(), -1));
        const auto descriptor = std::ranges::find(glance::app::text_encodings, selected,
            &glance::app::TextEncodingDescriptor::encoding);
        if (descriptor == glance::app::text_encodings.end()) return;
        current_text_encoding_ = selected;

        EncodingSelector().Content(box_value(option.Text()));
        glance::app::cancel_text_preview_read(current_text_reader_);
        current_text_.clear();
        text_line_endings_.clear();
        current_text_reader_.reset();
        current_text_has_more_ = false;
        text_chunk_loading_ = true;
        if (text_editor_ != nullptr)
        {
            text_editor_->clear();
        }
        set_text_loading(true);
        const auto generation = ++content_generation_;
        if (current_text_json_)
        {
            start_json_preview(
                current_text_path_,
                generation,
                current_text_encoding_);
        }
        if (current_text_csv_) start_csv_preview(current_text_path_, generation, current_text_encoding_);
        load_text_async(
            current_text_path_,
            current_text_markdown_,
            current_text_web_,
            generation,
            current_text_encoding_);
    }

    void MainWindow::TextEditorHost_Loaded(IInspectable const&, RoutedEventArgs const&)
    {
        update_text_editor_bounds();
        update_text_editor_visibility();
    }

    void MainWindow::TextEditorHost_SizeChanged(IInspectable const&, SizeChangedEventArgs const&)
    {
        update_text_editor_bounds();
        ensure_text_viewport_filled();
    }

    void MainWindow::show_text_font_size_overlay()
    {
        TextFontSizeOverlayText().Text(glance::app::localize_format(
            L"FontSizeOverlayFormat",
            { std::to_wstring(static_cast<int>(text_preferences_.font_size)) }));
        TextFontSizeOverlay().Visibility(Visibility::Visible);
        queue_native_surface_occlusion_update();

        if (font_size_overlay_timer_ == nullptr)
        {
            font_size_overlay_timer_ = DispatcherTimer();
            font_size_overlay_timer_.Interval(std::chrono::milliseconds(900));
            const auto weak = get_weak();
            font_size_overlay_timer_.Tick([weak](IInspectable const&, IInspectable const&) {
                if (const auto self = weak.get())
                {
                    self->font_size_overlay_timer_.Stop();
                    self->TextFontSizeOverlay().Visibility(Visibility::Collapsed);
                    self->queue_native_surface_occlusion_update();
                }
            });
        }
        font_size_overlay_timer_.Stop();
        font_size_overlay_timer_.Start();
    }

    void MainWindow::ImagePanel_SizeChanged(IInspectable const&, SizeChangedEventArgs const&)
    {
        update_image_fit_surface();
        update_image_zoom_map();
    }

    void MainWindow::PdfPanel_SizeChanged(IInspectable const&, SizeChangedEventArgs const&)
    {
        update_pdf_fit_surface();
    }

    void MainWindow::NativeDocumentPanel_Loaded(
        IInspectable const&,
        RoutedEventArgs const&)
    {
        update_native_preview_bounds();
    }

    void MainWindow::NativeDocumentPanel_SizeChanged(
        IInspectable const&,
        SizeChangedEventArgs const&)
    {
        update_native_preview_bounds();
    }

    void MainWindow::update_image_metadata_visibility()
    {
        const bool show = image_metadata_visible_ &&
            ImageMetadataText().Blocks().Size() != 0;
        ImageMetadataOverlay().Visibility(show ? Visibility::Visible : Visibility::Collapsed);
        ImageExifButton().IsChecked(image_metadata_visible_);
    }

    void MainWindow::ImageExifButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        image_metadata_visible_ = ImageExifButton().IsChecked().Value();
        update_image_metadata_visibility();
    }

    void MainWindow::ImageExifButton_RightTapped(
        IInspectable const&,
        RightTappedRoutedEventArgs const& args)
    {
        args.Handled(true);
        copy_text_to_clipboard(
            image_metadata_json_,
            L"Copy EXIF data",
            ImageExifIcon());
    }

    void MainWindow::set_image_zoom(float zoom, Windows::Foundation::Point anchor)
    {
        const float old_zoom = ImageScroller().ZoomFactor();
        const float new_zoom = std::clamp(zoom, 1.0F, 16.0F);
        if (std::abs(new_zoom - old_zoom) < 0.001F)
        {
            return;
        }

        const double horizontal =
            (ImageScroller().HorizontalOffset() + anchor.X) * new_zoom / old_zoom - anchor.X;
        const double vertical =
            (ImageScroller().VerticalOffset() + anchor.Y) * new_zoom / old_zoom - anchor.Y;
        static_cast<void>(ImageScroller().ChangeView(
            std::max(0.0, horizontal),
            std::max(0.0, vertical),
            new_zoom,
            true));
    }

    void MainWindow::update_image_zoom_controls()
    {
        const double zoom = std::clamp(
            static_cast<double>(ImageScroller().ZoomFactor()),
            1.0,
            16.0);
        if (std::abs(ImageZoomSlider().Value() - zoom) >= 0.001)
        {
            ImageZoomSlider().Value(zoom);
        }
        ImageZoomValueText().Text(formatted_zoom_factor(zoom));
        if (std::abs(zoom - 1.0) >= 0.001)
        {
            ImageZoomIcon().Foreground(Application::Current().Resources().Lookup(
                box_value(L"AccentTextFillColorPrimaryBrush")).as<Media::Brush>());
        }
        else
        {
            ImageZoomIcon().ClearValue(IconElement::ForegroundProperty());
        }
    }

    void MainWindow::update_image_transform_controls()
    {
        const auto update_icon = [](const FontIcon& icon, bool active) {
            if (active)
            {
                icon.Foreground(Application::Current().Resources().Lookup(
                    box_value(L"AccentTextFillColorPrimaryBrush")).as<Media::Brush>());
            }
            else
            {
                icon.ClearValue(IconElement::ForegroundProperty());
            }
        };
        update_icon(RotateIcon(), std::abs(image_rotation_) >= 0.001);
        update_icon(FlipIcon(), image_scale_x_ < 0.0 || image_scale_y_ < 0.0);
    }

    void MainWindow::ImageZoomButton_RightTapped(
        IInspectable const&,
        RightTappedRoutedEventArgs const& args)
    {
        set_image_zoom(
            1.0F,
            Windows::Foundation::Point{
                static_cast<float>(ImageScroller().ActualWidth() / 2.0),
                static_cast<float>(ImageScroller().ActualHeight() / 2.0) });
        args.Handled(true);
    }

    void MainWindow::ImageZoomSlider_ValueChanged(
        IInspectable const&,
        Controls::Primitives::RangeBaseValueChangedEventArgs const& args)
    {
        const float zoom = static_cast<float>(args.NewValue());
        ImageZoomValueText().Text(formatted_zoom_factor(zoom));
        if (current_kind_ != glance::app::PreviewKind::image)
        {
            return;
        }
        set_image_zoom(
            zoom,
            Windows::Foundation::Point{
                static_cast<float>(ImageScroller().ActualWidth() / 2.0),
                static_cast<float>(ImageScroller().ActualHeight() / 2.0) });
    }

    void MainWindow::ImageScroller_PointerWheelChanged(
        IInspectable const&,
        PointerRoutedEventArgs const& args)
    {
        const auto point = args.GetCurrentPoint(ImageScroller());
        const int delta = point.Properties().MouseWheelDelta();
        if (delta == 0)
        {
            return;
        }
        if (handle_gallery_wheel(delta))
        {
            args.Handled(true);
            return;
        }
        const float factor = std::pow(1.2F, static_cast<float>(delta) / 120.0F);
        set_image_zoom(ImageScroller().ZoomFactor() * factor, point.Position());
        args.Handled(true);
    }

    void MainWindow::ImageScroller_PointerPressed(
        IInspectable const&,
        PointerRoutedEventArgs const& args)
    {
        const auto point = args.GetCurrentPoint(ImageScroller());
        if (point.Properties().IsMiddleButtonPressed() && middle_click_gallery_enabled_)
        {
            toggle_gallery_mode();
            args.Handled(true);
            return;
        }
        if (!point.Properties().IsLeftButtonPressed() || ImageScroller().ZoomFactor() <= 1.001F)
        {
            return;
        }
        if (!ImageScroller().CapturePointer(args.Pointer()))
        {
            return;
        }
        image_panning_ = true;
        image_pan_start_ = point.Position();
        image_pan_horizontal_offset_ = ImageScroller().HorizontalOffset();
        image_pan_vertical_offset_ = ImageScroller().VerticalOffset();
        args.Handled(true);
    }

    void MainWindow::ImageScroller_PointerMoved(
        IInspectable const&,
        PointerRoutedEventArgs const& args)
    {
        if (!image_panning_)
        {
            return;
        }
        const auto point = args.GetCurrentPoint(ImageScroller());
        if (!point.Properties().IsLeftButtonPressed())
        {
            end_image_pan(args);
            return;
        }
        const auto position = point.Position();
        static_cast<void>(ImageScroller().ChangeView(
            std::max(0.0, image_pan_horizontal_offset_ + image_pan_start_.X - position.X),
            std::max(0.0, image_pan_vertical_offset_ + image_pan_start_.Y - position.Y),
            nullptr,
            true));
        args.Handled(true);
    }

    void MainWindow::end_image_pan(PointerRoutedEventArgs const& args)
    {
        if (!image_panning_)
        {
            return;
        }
        image_panning_ = false;
        ImageScroller().ReleasePointerCapture(args.Pointer());
        args.Handled(true);
    }

    void MainWindow::ImageScroller_PointerReleased(
        IInspectable const&,
        PointerRoutedEventArgs const& args)
    {
        end_image_pan(args);
    }

    void MainWindow::ImageScroller_PointerCanceled(
        IInspectable const&,
        PointerRoutedEventArgs const& args)
    {
        end_image_pan(args);
    }

    void MainWindow::ImageScroller_PointerCaptureLost(
        IInspectable const&,
        PointerRoutedEventArgs const& args)
    {
        image_panning_ = false;
        args.Handled(true);
    }

    void MainWindow::RotateButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        rotate_image(90.0);
    }

    void MainWindow::RotateButton_RightTapped(
        IInspectable const&,
        RightTappedRoutedEventArgs const& args)
    {
        rotate_image(-90.0);
        args.Handled(true);
    }

    void MainWindow::ImageScroller_ViewChanged(
        IInspectable const&,
        ScrollViewerViewChangedEventArgs const&)
    {
        update_image_zoom_controls();
        update_image_zoom_map();
        if (current_kind_ == glance::app::PreviewKind::image && ImageScroller().ZoomFactor() > 1.001F)
        {
            if (active_component_refinement_ != nullptr)
            {
                begin_component_refinement(content_generation_);
            }
            else if (!image_full_resolution_requested_ && !image_full_resolution_path_.empty())
            {
                image_full_resolution_requested_ = true;
                image_load_operation_ = load_image_async(
                    image_full_resolution_path_, content_generation_, true, true);
            }
        }
    }

    void MainWindow::ImageZoomMapOverlay_PointerPressed(
        IInspectable const&,
        PointerRoutedEventArgs const& args)
    {
        const auto point = args.GetCurrentPoint(ImageZoomMapCanvas());
        if (!point.Properties().IsLeftButtonPressed() ||
            !ImageZoomMapOverlay().CapturePointer(args.Pointer()))
        {
            return;
        }

        image_zoom_map_panning_ = true;
        move_image_viewport_from_zoom_map(point.Position());
        args.Handled(true);
    }

    void MainWindow::ImageZoomMapOverlay_PointerMoved(
        IInspectable const&,
        PointerRoutedEventArgs const& args)
    {
        if (!image_zoom_map_panning_)
        {
            return;
        }

        const auto point = args.GetCurrentPoint(ImageZoomMapCanvas());
        if (!point.Properties().IsLeftButtonPressed())
        {
            end_image_zoom_map_pan(args);
            return;
        }

        move_image_viewport_from_zoom_map(point.Position());
        args.Handled(true);
    }

    void MainWindow::end_image_zoom_map_pan(PointerRoutedEventArgs const& args)
    {
        if (!image_zoom_map_panning_)
        {
            return;
        }

        image_zoom_map_panning_ = false;
        ImageZoomMapOverlay().ReleasePointerCapture(args.Pointer());
        args.Handled(true);
    }

    void MainWindow::ImageZoomMapOverlay_PointerReleased(
        IInspectable const&,
        PointerRoutedEventArgs const& args)
    {
        end_image_zoom_map_pan(args);
    }

    void MainWindow::ImageZoomMapOverlay_PointerCanceled(
        IInspectable const&,
        PointerRoutedEventArgs const& args)
    {
        end_image_zoom_map_pan(args);
    }

    void MainWindow::ImageZoomMapOverlay_PointerCaptureLost(
        IInspectable const&,
        PointerRoutedEventArgs const& args)
    {
        image_zoom_map_panning_ = false;
        args.Handled(true);
    }

    void MainWindow::rotate_image(double degrees)
    {
        image_rotation_ = std::fmod(image_rotation_ + degrees + 360.0, 360.0);
        ImageTransform().Rotation(image_rotation_);
        update_image_transform_controls();
        fit_image_to_viewport();
    }

    void MainWindow::FlipButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        flip_image(true);
    }

    void MainWindow::FlipButton_RightTapped(
        IInspectable const&,
        RightTappedRoutedEventArgs const& args)
    {
        flip_image(false);
        args.Handled(true);
    }

    void MainWindow::flip_image(bool horizontal)
    {
        const bool swaps_axes =
            static_cast<int>(std::lround(image_rotation_)) % 180 != 0;
        if (horizontal != swaps_axes)
        {
            image_scale_x_ = -image_scale_x_;
            ImageTransform().ScaleX(image_scale_x_);
        }
        else if (active_file_directory_descriptor_.info_fields.empty())
        {
            image_scale_y_ = -image_scale_y_;
            ImageTransform().ScaleY(image_scale_y_);
        }
        update_image_transform_controls();
        update_image_zoom_map();
    }

    void MainWindow::show_media_controls()
    {
        const bool reveal_native_controls = native_media_active_ &&
            MediaControlsOverlay().Opacity() <= 0.0;
        media_controls_idle_ticks_ = 0;
        MediaControlsOverlay().Opacity(1.0);
        MediaControlsOverlay().IsHitTestVisible(!media_fallback_attempted_ || software_media_source_ != nullptr);
        if (reveal_native_controls)
        {
            update_native_preview_occlusions();
        }
    }

    void MainWindow::stop_media_playback()
    {
        media_primary_tap_ = false;
        MediaPausedOverlay().Visibility(Visibility::Collapsed);
        media_timer_.Stop();
        const auto player = media_player_;
        MediaPreview().SetMediaPlayer(nullptr);
        media_player_ = nullptr;
        if (player)
        {
            try { player.Pause(); } catch (const hresult_error&) {}
            try { player.Source(nullptr); } catch (const hresult_error&) {}
        }
        if (software_media_opening_cancellation_) software_media_opening_cancellation_->store(true);
        software_media_opening_cancellation_.reset();
        if (software_media_source_) software_media_source_->cancel();
        software_media_source_.reset();
        media_fallback_attempted_ = false;
        failed_system_media_item_ = nullptr;
        media_play_intent_ = false;
        if (native_media_active_)
        {
            release_native_preview_surface();
        }
        media_playback_item_ = nullptr;
        media_playback_generation_ = 0;
        media_playback_info_.clear();
    }

    void MainWindow::update_media_controls()
    try
    {
        if (MediaPanel().Visibility() != Visibility::Visible)
        {
            return;
        }
        if (native_media_active_)
        {
            if (native_preview_surface_ != nullptr && native_preview_ready_ &&
                !native_media_query_in_flight_)
            {
                native_media_query_in_flight_ = true;
                query_native_media_state_async(
                    native_preview_surface_,
                    content_generation_);
            }
            return;
        }
        if (media_player_ == nullptr)
        {
            return;
        }
        const auto player = media_player_;
        const auto session = player.PlaybackSession();
        const double duration = std::max(0.0, session.NaturalDuration().count() / 10000000.0);
        const double position = std::max(0.0, session.Position().count() / 10000000.0);
        updating_media_position_ = true;
        MediaSeekSlider().Maximum(std::max(1.0, duration));
        MediaSeekSlider().Value(std::min(position, std::max(1.0, duration)));
        updating_media_position_ = false;

        MediaTimeText().Text(
            format_media_duration(position) + L" / " +
            format_media_duration(duration));
        const bool playing = session.PlaybackState() == Windows::Media::Playback::MediaPlaybackState::Playing;
        if (playing || std::chrono::steady_clock::now() >= media_pause_overlay_deadline_)
        {
            MediaPausedOverlay().Visibility(Visibility::Collapsed);
        }
        MediaPlayPauseIcon().Glyph(playing ? L"\xE769" : L"\xE768");
        MediaMuteIcon().Glyph(player.IsMuted() || player.Volume() == 0.0 ? L"\xE74F" : L"\xE767");

        if (!media_is_audio_ && playing && MediaControlsOverlay().Opacity() > 0.0)
        {
            ++media_controls_idle_ticks_;
            if (media_controls_idle_ticks_ >= 10)
            {
                MediaControlsOverlay().Opacity(0.0);
                MediaControlsOverlay().IsHitTestVisible(false);
                update_native_preview_occlusions();
            }
        }
    }
    catch (const hresult_error& error)
    {
        updating_media_position_ = false;
        media_timer_.Stop();
        glance::contracts::log_event(L"Media session unavailable: " + std::to_wstring(static_cast<HRESULT>(error.code())));
        handle_media_failure(media_playback_item_, error.code());
    }

    void MainWindow::MediaPanel_Tapped(IInspectable const&, TappedRoutedEventArgs const& args)
    {
        if (!std::exchange(media_primary_tap_, false)) return;
        if (media_is_audio_ || native_media_active_ || MediaPreview().MediaPlayer() == nullptr ||
            is_interactive_preview_source(args.OriginalSource())) return;
        auto source = args.OriginalSource().try_as<DependencyObject>();
        while (source && source != MediaPanel())
        {
            if (source == MediaControlsOverlay()) return;
            source = Media::VisualTreeHelper::GetParent(source);
        }
        MediaPlayPauseButton_Click(nullptr, nullptr);
        args.Handled(true);
    }

    void MainWindow::MediaPanel_PointerMoved(IInspectable const&, PointerRoutedEventArgs const&)
    {
        show_media_controls();
    }

    void MainWindow::MediaPanel_PointerPressed(
        IInspectable const&,
        PointerRoutedEventArgs const& args)
    {
        const auto point = args.GetCurrentPoint(MediaPanel());
        media_primary_tap_ = point.Properties().IsLeftButtonPressed() &&
            !point.Properties().IsMiddleButtonPressed() && !point.Properties().IsRightButtonPressed();
        if (point.Properties().IsMiddleButtonPressed() && middle_click_gallery_enabled_)
        {
            toggle_gallery_mode();
            args.Handled(true);
        }
    }

    void MainWindow::MediaPanel_PointerWheelChanged(
        IInspectable const&,
        PointerRoutedEventArgs const& args)
    try
    {
        if (current_kind_ != glance::app::PreviewKind::media)
        {
            return;
        }

        const int delta = args.GetCurrentPoint(MediaPanel()).Properties().MouseWheelDelta();
        if (delta == 0)
        {
            return;
        }
        if (handle_gallery_wheel(delta))
        {
            args.Handled(true);
            return;
        }
        if (native_media_active_)
        {
            if ((GetKeyState(VK_CONTROL) & 0x8000) != 0)
            {
                args.Handled(true);
                media_volume_wheel_delta_ += delta;
                const int steps = media_volume_wheel_delta_ / WHEEL_DELTA;
                media_volume_wheel_delta_ %= WHEEL_DELTA;
                if (steps != 0)
                {
                    MediaVolumeSlider().Value(std::clamp(
                        MediaVolumeSlider().Value() + steps * 5.0,
                        0.0,
                        100.0));
                    native_media_state_.flags &=
                        ~glance::contracts::native_preview::media_state_muted;
                    send_native_media_control_async(
                        native_preview_surface_,
                        NativeMediaControl::muted,
                        0);
                }
            }
            return;
        }
        if (media_player_ == nullptr ||
            (media_fallback_attempted_ && !software_media_source_))
        {
            return;
        }

        args.Handled(true);
        const auto player = media_player_;
        if ((GetKeyState(VK_CONTROL) & 0x8000) != 0)
        {
            media_volume_wheel_delta_ += delta;
            const int steps = media_volume_wheel_delta_ / WHEEL_DELTA;
            media_volume_wheel_delta_ %= WHEEL_DELTA;
            if (steps != 0)
            {
                const double volume = std::clamp(
                    MediaVolumeSlider().Value() + steps * 5.0,
                    0.0,
                    100.0);
                MediaVolumeSlider().Value(volume);
                if (volume > 0.0)
                {
                    player.IsMuted(false);
                }
            }
        }
        else
        {
            media_seek_wheel_delta_ += reverse_media_seek_wheel_ ? -delta : delta;
            const int steps = media_seek_wheel_delta_ / WHEEL_DELTA;
            media_seek_wheel_delta_ %= WHEEL_DELTA;
            if (steps != 0)
            {
                const auto session = player.PlaybackSession();
                const double duration = std::max(
                    0.0,
                    session.NaturalDuration().count() / 10000000.0);
                if (duration > 0.0)
                {
                    const double seek_step = std::clamp(std::floor(duration / 20.0), 1.0, 5.0);
                    const double position = std::clamp(
                        session.Position().count() / 10000000.0 + steps * seek_step,
                        0.0,
                        duration);
                    session.Position(std::chrono::duration_cast<Windows::Foundation::TimeSpan>(
                        std::chrono::duration<double>(position)));
                    updating_media_position_ = true;
                    MediaSeekSlider().Value(position);
                    updating_media_position_ = false;
                }
            }
        }
        show_media_controls();
        update_media_controls();
    }
    catch (const hresult_error& error)
    {
        updating_media_position_ = false;
        handle_media_failure(media_playback_item_, error.code());
    }

    void MainWindow::MediaPlayPauseButton_Click(IInspectable const&, RoutedEventArgs const&)
    try
    {
        if (native_media_active_ && native_preview_surface_ != nullptr)
        {
            const bool playing = (native_media_state_.flags &
                glance::contracts::native_preview::media_state_playing) != 0;
            if (playing)
            {
                native_media_state_.flags &=
                    ~glance::contracts::native_preview::media_state_playing;
            }
            else
            {
                native_media_state_.flags |=
                    glance::contracts::native_preview::media_state_playing;
            }
            send_native_media_control_async(
                native_preview_surface_,
                playing ? NativeMediaControl::pause : NativeMediaControl::play);
            MediaPlayPauseIcon().Glyph(playing ? L"\xE768" : L"\xE769");
            show_media_controls();
            return;
        }
        if (media_player_ == nullptr)
        {
            return;
        }
        const auto player = media_player_;
        if (player.PlaybackSession().PlaybackState() == Windows::Media::Playback::MediaPlaybackState::Playing)
        {
            media_play_intent_ = false;
            player.Pause();
        }
        else
        {
            media_play_intent_ = true;
            player.Play();
        }
        media_pause_overlay_deadline_ = std::chrono::steady_clock::now() + std::chrono::seconds(1);
        MediaPausedOverlay().Visibility(
            !media_is_audio_ && !media_play_intent_ && MediaPreview().MediaPlayer() != nullptr
                ? Visibility::Visible : Visibility::Collapsed);
        MediaPlayPauseIcon().Glyph(media_play_intent_ ? L"\xE769" : L"\xE768");
        show_media_controls();
    }

    catch (const hresult_error& error)
    {
        handle_media_failure(media_playback_item_, error.code());
    }

    void MainWindow::MediaMuteButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        if (native_media_active_ && native_preview_surface_ != nullptr)
        {
            const bool muted = (native_media_state_.flags &
                glance::contracts::native_preview::media_state_muted) != 0;
            if (muted)
            {
                native_media_state_.flags &=
                    ~glance::contracts::native_preview::media_state_muted;
            }
            else
            {
                native_media_state_.flags |=
                    glance::contracts::native_preview::media_state_muted;
            }
            send_native_media_control_async(
                native_preview_surface_,
                NativeMediaControl::muted,
                muted ? 0 : 1);
            MediaMuteIcon().Glyph(muted ? L"\xE767" : L"\xE74F");
            show_media_controls();
            return;
        }
        if (media_player_ == nullptr)
        {
            return;
        }
        const auto player = media_player_;
        player.IsMuted(!player.IsMuted());
        MediaMuteIcon().Glyph(player.IsMuted() ? L"\xE74F" : L"\xE767");
        show_media_controls();
    }

    void MainWindow::GalleryModeButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        toggle_gallery_mode();
        GalleryModeButton().IsChecked(gallery_mode_ != GalleryMode::inactive);
    }

    void MainWindow::GalleryModeButton_RightTapped(
        IInspectable const&,
        RightTappedRoutedEventArgs const& args)
    {
        if (gallery_mode_ == GalleryMode::inactive)
        {
            gallery_same_extension_override_ = true;
            open_gallery();
        }
        else
        {
            leave_gallery(true);
        }
        GalleryModeButton().IsChecked(gallery_mode_ != GalleryMode::inactive);
        args.Handled(true);
    }

    void MainWindow::MediaSeekSlider_ValueChanged(
        IInspectable const&,
        Primitives::RangeBaseValueChangedEventArgs const& args)
    try
    {
        if (!updating_media_position_ && native_media_active_ && native_preview_surface_ != nullptr)
        {
            send_native_media_control_async(native_preview_surface_, NativeMediaControl::seek,
                static_cast<std::int64_t>(std::llround(args.NewValue() * 10000000.0)));
            show_media_controls();
        }
        else if (!updating_media_position_ && media_player_ != nullptr)
        {
            media_player_.PlaybackSession().Position(
                std::chrono::duration_cast<Windows::Foundation::TimeSpan>(
                    std::chrono::duration<double>(args.NewValue())));
            show_media_controls();
        }
    }
    catch (const hresult_error& error)
    {
        handle_media_failure(media_playback_item_, error.code());
    }

    void MainWindow::MediaVolumeSlider_ValueChanged(
        IInspectable const&,
        Primitives::RangeBaseValueChangedEventArgs const& args)
    {
        if (native_media_active_ && native_preview_surface_ != nullptr)
        {
            native_media_state_.volume_percent = static_cast<std::uint32_t>(
                std::clamp(args.NewValue(), 0.0, 100.0));
            send_native_media_control_async(
                native_preview_surface_,
                NativeMediaControl::volume,
                static_cast<std::int64_t>(native_media_state_.volume_percent));
            show_media_controls();
        }
        else if (media_player_ != nullptr)
        {
            media_player_.Volume(args.NewValue() / 100.0);
            show_media_controls();
        }
    }

    void MainWindow::PreviousPdfPageButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        if (pdf_render_client_ == nullptr || pdf_page_index_ == 0)
        {
            return;
        }
        navigate_to_pdf_page(pdf_page_index_ - 1);
    }

    void MainWindow::NextPdfPageButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        if (pdf_render_client_ == nullptr || pdf_page_index_ + 1 >= pdf_page_count_)
        {
            return;
        }
        navigate_to_pdf_page(pdf_page_index_ + 1);
    }

    void MainWindow::PdfThumbnailsButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        show_pdf_navigation(true);
    }

    void MainWindow::PdfOutlineButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        show_pdf_navigation(false);
    }

    void MainWindow::PdfThumbnailList_SelectionChanged(
        IInspectable const&,
        SelectionChangedEventArgs const&)
    {
        if (pdf_thumbnail_selection_updating_ || PdfThumbnailList().SelectedIndex() < 0)
        {
            return;
        }
        navigate_to_pdf_page(static_cast<std::uint32_t>(PdfThumbnailList().SelectedIndex()));
    }

    void MainWindow::PdfOutlineEntry_Click(IInspectable const& sender, RoutedEventArgs const&)
    {
        const auto button = sender.try_as<Button>();
        if (button == nullptr || button.Tag() == nullptr)
        {
            return;
        }
        navigate_to_pdf_page(unbox_value<std::uint32_t>(button.Tag()));
    }

    void MainWindow::PasswordPromptSubmitButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        submit_password();
    }

    void MainWindow::PasswordPromptInput_KeyDown(IInspectable const&, KeyRoutedEventArgs const& args)
    {
        if (args.Key() == Windows::System::VirtualKey::Enter)
        {
            args.Handled(true);
            submit_password();
        }
    }

    void MainWindow::show_pdf_navigation(bool thumbnails)
    {
        const bool show_outline = !thumbnails && !pdf_outline_.empty();
        PdfThumbnailsButton().IsChecked(!show_outline);
        PdfOutlineButton().IsChecked(show_outline);
        PdfThumbnailList().Visibility(show_outline ? Visibility::Collapsed : Visibility::Visible);
        PdfOutlineTree().Visibility(show_outline ? Visibility::Visible : Visibility::Collapsed);
        if (!show_outline)
        {
            sync_pdf_thumbnail_selection();
        }
    }

    void MainWindow::sync_pdf_thumbnail_selection()
    {
        const auto items = PdfThumbnailList().Items();
        if (pdf_page_index_ >= items.Size())
        {
            return;
        }
        pdf_thumbnail_selection_updating_ = true;
        PdfThumbnailList().SelectedIndex(static_cast<std::int32_t>(pdf_page_index_));
        pdf_thumbnail_selection_updating_ = false;
        PdfThumbnailList().ScrollIntoView(items.GetAt(pdf_page_index_));
    }

    void MainWindow::build_pdf_navigation(std::uint64_t generation)
    {
        pdf_thumbnail_selection_updating_ = true;
        PdfThumbnailList().Items().Clear();
        PdfOutlineTree().RootNodes().Clear();
        pdf_thumbnail_items_built_ = 0;
        pdf_thumbnail_selection_updating_ = false;

        std::vector<TreeViewNode> parents;
        for (const auto& outline : pdf_outline_)
        {
            Button button;
            button.HorizontalAlignment(HorizontalAlignment::Stretch);
            button.HorizontalContentAlignment(HorizontalAlignment::Left);
            button.Background(nullptr);
            button.BorderThickness(Thickness{ 0 });
            button.Padding(Thickness{ 4, 2, 4, 2 });
            button.IsEnabled(outline.page_index >= 0 &&
                static_cast<std::uint32_t>(outline.page_index) < pdf_page_count_);
            if (button.IsEnabled())
            {
                button.Tag(box_value(static_cast<std::uint32_t>(outline.page_index)));
                button.Click({ this, &MainWindow::PdfOutlineEntry_Click });
            }
            TextBlock text;
            text.Text(outline.title);
            text.TextTrimming(TextTrimming::CharacterEllipsis);
            button.Content(text);
            TreeViewNode node;
            node.Content(button);
            const std::size_t depth = std::min<std::size_t>(outline.depth, parents.size());
            if (depth == 0)
            {
                PdfOutlineTree().RootNodes().Append(node);
            }
            else
            {
                parents[depth - 1].Children().Append(node);
            }
            if (parents.size() > depth)
            {
                parents.resize(depth);
            }
            parents.push_back(node);
        }
        PdfOutlineButton().IsEnabled(!pdf_outline_.empty());
        show_pdf_navigation(true);
        append_pdf_thumbnail_batch(generation);
    }

    void MainWindow::append_pdf_thumbnail_batch(std::uint64_t generation)
    {
        if (generation != content_generation_ || pdf_render_client_ == nullptr)
        {
            return;
        }
        constexpr std::uint32_t batch_size = 64;
        const auto end = pdf_thumbnail_items_built_ +
            std::min(batch_size, pdf_page_count_ - pdf_thumbnail_items_built_);
        for (std::uint32_t page = pdf_thumbnail_items_built_; page < end; ++page)
        {
            PdfThumbnailList().Items().Append(box_value(page));
        }
        pdf_thumbnail_items_built_ = end;
        if (end < pdf_page_count_)
        {
            const auto weak = get_weak();
            static_cast<void>(DispatcherQueue().TryEnqueue([weak, generation] {
                if (const auto self = weak.get())
                {
                    self->append_pdf_thumbnail_batch(generation);
                }
            }));
            return;
        }
        sync_pdf_thumbnail_selection();
    }

    void MainWindow::PdfThumbnailList_ContainerContentChanging(
        ListViewBase const&, ContainerContentChangingEventArgs const& args)
    {
        const auto root = args.ItemContainer().ContentTemplateRoot().try_as<FrameworkElement>();
        if (root == nullptr) return;
        const auto image = root.FindName(L"ThumbnailImage").try_as<Image>();
        if (image == nullptr) return;
        if (image.Tag() != nullptr)
        {
            const auto old_page = unbox_value<std::uint32_t>(image.Tag());
            if (const auto found = pdf_thumbnail_cancellations_.find(old_page);
                found != pdf_thumbnail_cancellations_.end())
            {
                found->second->store(true);
                pdf_thumbnail_cancellations_.erase(found);
            }
        }
        image.Source(nullptr);
        image.Tag(nullptr);
        if (args.InRecycleQueue() || pdf_render_client_ == nullptr) return;
        const auto page = unbox_value<std::uint32_t>(args.Item());
        image.Tag(box_value(page));
        root.FindName(L"ThumbnailLabel").as<TextBlock>().Text(std::to_wstring(page + 1));
        auto cancellation = std::make_shared<std::atomic_bool>(false);
        pdf_thumbnail_cancellations_[page] = cancellation;
        glance::contracts::log_event(L"PDF thumbnail realized: page=" + std::to_wstring(page));
        load_pdf_thumbnail_async(page, content_generation_, make_weak(image), std::move(cancellation));
        args.Handled(true);
    }

    void MainWindow::navigate_to_pdf_page(std::uint32_t page_index)
    {
        if (pdf_render_client_ == nullptr || page_index >= pdf_page_count_ ||
            page_index == pdf_page_index_)
        {
            return;
        }
        pdf_panning_ = false;
        pdf_page_index_ = page_index;
        static_cast<void>(PdfScroller().ChangeView(nullptr, nullptr, 1.0F, true));
        render_pdf_page_async(page_index, content_generation_, true);
    }

    void MainWindow::show_password_prompt(
        PasswordPromptTarget target,
        bool invalid_password)
    {
        password_prompt_target_ = target;
        PasswordPromptTitle().Text(glance::app::localize(L"PasswordPromptTitle"));
        PasswordPromptError().Text(
            invalid_password ? glance::app::localize(L"PasswordIncorrect") : L"");
        PasswordPromptError().Visibility(
            invalid_password ? Visibility::Visible : Visibility::Collapsed);
        PasswordPromptInput().Password(L"");
        update_input_activation();
        PasswordPromptOverlay().Visibility(Visibility::Visible);
        if (GetForegroundWindow() == window_)
        {
            password_prompt_focused_ = true;
            update_state();
            PasswordPromptInput().Focus(FocusState::Programmatic);
        }
    }

    void MainWindow::hide_password_prompt()
    {
        const bool was_focused = password_prompt_focused_;
        password_prompt_target_ = PasswordPromptTarget::none;
        password_prompt_focused_ = false;
        PasswordPromptInput().Password(L"");
        PasswordPromptError().Text(L"");
        PasswordPromptError().Visibility(Visibility::Collapsed);
        PasswordPromptOverlay().Visibility(Visibility::Collapsed);
        update_input_activation();
        if (was_focused)
        {
            update_state();
        }
    }

    void MainWindow::update_input_activation() noexcept
    {
        const bool enabled = password_prompt_target_ != PasswordPromptTarget::none ||
            TextSearchPanel().Visibility() == Visibility::Visible ||
            (active_component_view_ && component_input_active_);
        if (window_ == nullptr || input_activation_enabled_ == enabled)
        {
            return;
        }
        auto extended_style = GetWindowLongPtrW(window_, GWL_EXSTYLE);
        if (enabled)
        {
            extended_style &= ~static_cast<LONG_PTR>(WS_EX_NOACTIVATE);
        }
        else
        {
            extended_style |= WS_EX_NOACTIVATE;
        }
        SetWindowLongPtrW(window_, GWL_EXSTYLE, extended_style);
        SetWindowPos(
            window_,
            nullptr,
            0,
            0,
            0,
            0,
            SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOOWNERZORDER |
                SWP_NOACTIVATE | SWP_FRAMECHANGED);
        input_activation_enabled_ = enabled;
    }

    void MainWindow::submit_password()
    {
        if (PasswordPromptOverlay().Visibility() != Visibility::Visible)
        {
            return;
        }
        const auto target = password_prompt_target_;
        const std::wstring password = PasswordPromptInput().Password().c_str();
        PasswordPromptSubmitButton().IsEnabled(false);
        PasswordPromptError().Visibility(Visibility::Collapsed);
        hide_password_prompt();
        PasswordPromptSubmitButton().IsEnabled(true);
        if (target == PasswordPromptTarget::pdf && !pdf_source_path_.empty())
        {
            PdfLoadingText().Text(glance::app::localize(L"LoadingPdf"));
            PdfLoadingOverlay().Visibility(Visibility::Visible);
            load_pdf_async(pdf_source_path_, content_generation_, password);
        }
        else if (target == PasswordPromptTarget::archive &&
                 active_component_file_directory_ != nullptr)
        {
            ArchiveStatusText().Text(glance::app::localize(L"LoadingArchive"));
            load_component_file_directory_async(
                active_component_file_directory_,
                password,
                content_generation_);
        }
    }

    void MainWindow::PdfScroller_PointerWheelChanged(
        IInspectable const&,
        PointerRoutedEventArgs const& args)
    {
        if ((GetKeyState(VK_CONTROL) & 0x8000) != 0)
        {
            pdf_wheel_delta_ = 0;
            return;
        }
        if (PdfScroller().ZoomFactor() > 1.001F || pdf_render_client_ == nullptr)
        {
            pdf_wheel_delta_ = 0;
            return;
        }

        pdf_wheel_delta_ += args.GetCurrentPoint(PdfFitSurface()).Properties().MouseWheelDelta();
        if (std::abs(pdf_wheel_delta_) >= WHEEL_DELTA)
        {
            if (pdf_wheel_delta_ > 0 && pdf_page_index_ > 0)
            {
                navigate_to_pdf_page(pdf_page_index_ - 1);
            }
            else if (pdf_wheel_delta_ < 0 && pdf_page_index_ + 1 < pdf_page_count_)
            {
                navigate_to_pdf_page(pdf_page_index_ + 1);
            }
            pdf_wheel_delta_ = 0;
        }
        args.Handled(true);
    }

    void MainWindow::PdfScroller_PointerPressed(
        IInspectable const&,
        PointerRoutedEventArgs const& args)
    {
        const auto point = args.GetCurrentPoint(PdfScroller());
        if (!point.Properties().IsLeftButtonPressed() ||
            !glance::app::zoom_allows_pan(PdfScroller().ZoomFactor()))
        {
            return;
        }
        if (!PdfScroller().CapturePointer(args.Pointer()))
        {
            return;
        }
        pdf_panning_ = true;
        pdf_pan_start_ = point.Position();
        pdf_pan_horizontal_offset_ = PdfScroller().HorizontalOffset();
        pdf_pan_vertical_offset_ = PdfScroller().VerticalOffset();
        args.Handled(true);
    }

    void MainWindow::PdfScroller_PointerMoved(
        IInspectable const&,
        PointerRoutedEventArgs const& args)
    {
        if (!pdf_panning_)
        {
            return;
        }
        const auto point = args.GetCurrentPoint(PdfScroller());
        if (!point.Properties().IsLeftButtonPressed())
        {
            end_pdf_pan(args);
            return;
        }
        const auto position = point.Position();
        const auto offsets = glance::app::calculate_pan_offsets(
            { pdf_pan_horizontal_offset_, pdf_pan_vertical_offset_ },
            { pdf_pan_start_.X, pdf_pan_start_.Y },
            { position.X, position.Y });
        static_cast<void>(PdfScroller().ChangeView(
            offsets.horizontal,
            offsets.vertical,
            nullptr,
            true));
        args.Handled(true);
    }

    void MainWindow::end_pdf_pan(PointerRoutedEventArgs const& args)
    {
        if (!pdf_panning_)
        {
            return;
        }
        pdf_panning_ = false;
        PdfScroller().ReleasePointerCapture(args.Pointer());
        args.Handled(true);
    }

    void MainWindow::PdfScroller_PointerReleased(
        IInspectable const&,
        PointerRoutedEventArgs const& args)
    {
        end_pdf_pan(args);
    }

    void MainWindow::PdfScroller_PointerCanceled(
        IInspectable const&,
        PointerRoutedEventArgs const& args)
    {
        end_pdf_pan(args);
    }

    void MainWindow::PdfScroller_PointerCaptureLost(
        IInspectable const&,
        PointerRoutedEventArgs const& args)
    {
        pdf_panning_ = false;
        args.Handled(true);
    }

    void MainWindow::PinButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        const bool pin_requested = PinButton().IsChecked().Value();
        if (detached_ && !pin_requested)
        {
            stop_detached_focus_monitor();
            clear_preview_content();
            Close();
            return;
        }

        pinned_ = pin_requested;
        if (pinned_)
        {
            topmost_ = true;
            TopmostButton().IsChecked(true);
            set_topmost(true);
        }
        update_window_action_visibility();
        update_state();
    }

    void MainWindow::update_window_action_visibility()
    {
        const auto visibility = pinned_ ? Visibility::Collapsed : Visibility::Visible;
        TopmostButton().Visibility(visibility);
        ClosePreviewButton().Visibility(visibility);
    }

    void MainWindow::update_state()
    {
        if (!visible_)
        {
            state_ = glance::contracts::PreviewWindowState::hidden;
        }
        else if (((password_prompt_target_ != PasswordPromptTarget::none && password_prompt_focused_) ||
                  (((active_component_view_ && component_input_active_) || TextSearchPanel().Visibility() == Visibility::Visible) && GetForegroundWindow() == window_)) &&
                 !detached_)
        {
            state_ = glance::contracts::PreviewWindowState::active_interactive;
        }
        else if (detached_)
        {
            state_ = pinned_
                ? glance::contracts::PreviewWindowState::detached_pinned_topmost
                : glance::contracts::PreviewWindowState::detached_unpinned;
        }
        else if (pinned_ && topmost_)
        {
            detached_ = true;
            state_ = glance::contracts::PreviewWindowState::detached_pinned_topmost;
        }
        else if (pinned_)
        {
            state_ = glance::contracts::PreviewWindowState::active_pinned;
        }
        else if (topmost_)
        {
            state_ = glance::contracts::PreviewWindowState::active_topmost;
        }
        else
        {
            state_ = glance::contracts::PreviewWindowState::active_following;
        }

        if (state_callback_)
        {
            state_callback_(instance_id_, state_);
        }
    }

    void MainWindow::set_topmost(bool enabled)
    {
        SetWindowPos(
            window_,
            enabled ? HWND_TOPMOST : HWND_NOTOPMOST,
            0,
            0,
            0,
            0,
            SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    }

    void MainWindow::start_detached_focus_monitor()
    {
        if (focus_timer_ == nullptr)
        {
            focus_timer_ = DispatcherTimer();
            focus_timer_.Interval(std::chrono::milliseconds(100));
            const auto weak = get_weak();
            focus_timer_.Tick([weak](IInspectable const&, IInspectable const&)
            {
                if (const auto self = weak.get();
                    self != nullptr && GetForegroundWindow() != self->foreground_when_unpinned_)
                {
                    self->stop_detached_focus_monitor();
                    self->Close();
                }
            });
        }
        focus_timer_.Start();
    }

    void MainWindow::stop_detached_focus_monitor()
    {
        if (focus_timer_ != nullptr)
        {
            focus_timer_.Stop();
        }
    }

    void MainWindow::FileList_ContainerContentChanging(
        ListViewBase const&, ContainerContentChangingEventArgs const& args)
    {
        try
        {
            const auto container = args.ItemContainer();
            const auto row = container.ContentTemplateRoot().try_as<Grid>();
            if (!row) return;
            row.Tag(nullptr);
            ToolTipService::SetToolTip(row, nullptr);
            const auto image = row.FindName(L"FileListIcon").as<Image>();
            const auto fallback = row.FindName(L"FileListFallbackIcon").as<FontIcon>();
            image.Source(nullptr);
            image.Visibility(Visibility::Collapsed);
            fallback.Visibility(Visibility::Visible);
            if (args.InRecycleQueue()) return;
            const auto index = unbox_value_or<std::uint32_t>(args.Item(), std::numeric_limits<std::uint32_t>::max());
            if (index >= files_.size()) return;
            const auto& file = files_[index];
            const bool folder = (file.attributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
            const std::filesystem::path name(file.display_name);
            const auto extension = folder ? std::wstring{} : name.extension().wstring();
            row.Tag(box_value(index));
            row.FindName(L"FileListNameText").as<TextBlock>().Text(
                extension.empty() ? file.display_name : name.stem().wstring());
            const auto extension_text = row.FindName(L"FileListExtensionText").as<TextBlock>();
            extension_text.Text(extension);
            extension_text.Visibility(extension.empty() ? Visibility::Collapsed : Visibility::Visible);
            fallback.Glyph(folder ? L"\xE8B7" : L"\xE8A5");
            ToolTipService::SetToolTip(row, box_value(file.display_name));
            Automation::AutomationProperties::SetName(container, file.display_name);
            args.Handled(true);
            load_file_list_icon_async(file.display_name, folder, index, file_list_generation_, make_weak(row));
        }
        catch (const hresult_error&)
        {
            glance::contracts::log_event(L"File list row presentation failed.");
        }
    }

    fire_and_forget MainWindow::load_file_list_icon_async(
        std::wstring path, bool is_folder, std::uint32_t index, std::uint64_t generation, weak_ref<Grid> row)
    {
        try
        {
            const auto weak = get_weak();
            const auto dispatcher = DispatcherQueue();
            const auto root = FileList().XamlRoot();
            const auto pixel_size = static_cast<std::uint32_t>(std::ceil(16.0 * (root ? root.RasterizationScale() : 1.0)));
            co_await resume_background();
            auto bitmap = glance::app::load_shell_icon(path, is_folder, pixel_size, true);
            if (!bitmap) co_return;
            static_cast<void>(dispatcher.TryEnqueue([weak, row, bitmap = std::move(bitmap), index, generation] {
                try
                {
                    const auto self = weak.get();
                    const auto target = row.get();
                    if (!self || !target || generation != self->file_list_generation_ ||
                        unbox_value_or<std::uint32_t>(target.Tag(), std::numeric_limits<std::uint32_t>::max()) != index)
                        return;
                    const auto source = glance::app::create_shell_icon_source(*bitmap);
                    if (!source) return;
                    const auto image = target.FindName(L"FileListIcon").as<Image>();
                    image.Source(source);
                    image.Visibility(Visibility::Visible);
                    target.FindName(L"FileListFallbackIcon").as<FontIcon>().Visibility(Visibility::Collapsed);
                }
                catch (const hresult_error&) {}
            }));
        }
        catch (const hresult_error&) {}
    }

    void MainWindow::FileList_SelectionChanged(IInspectable const&, SelectionChangedEventArgs const&)
    {
        const int index = FileList().SelectedIndex();
        if (index >= 0)
        {
            present_file(static_cast<std::uint32_t>(index));
        }
    }

    void MainWindow::CopyPathButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        if (current_index_ >= files_.size())
        {
            return;
        }
        try
        {
            Windows::ApplicationModel::DataTransfer::DataPackage package;
            const auto& file = files_[current_index_];
            std::wstring path = file.is_filesystem
                ? file.path
                : file.parsing_name;
            const auto preferences = glance::app::load_path_copy_preferences();
            if (preferences.use_unix_separators)
            {
                std::replace(path.begin(), path.end(), L'\\', L'/');
            }
            if (preferences.quote_path)
            {
                path = L"\"" + path + L"\"";
            }
            package.SetText(path);
            Windows::ApplicationModel::DataTransfer::Clipboard::SetContent(package);
            Windows::ApplicationModel::DataTransfer::Clipboard::Flush();
            show_copy_feedback(CopyPathIcon());
        }
        catch (const hresult_error& error)
        {
            glance::contracts::log_event(
                L"Copy path failed: " + std::wstring(error.message()));
        }
    }

    fire_and_forget MainWindow::CopyPathButton_RightTapped(
        IInspectable const&,
        RightTappedRoutedEventArgs const& args)
    {
        args.Handled(true);
        if (current_index_ >= files_.size())
        {
            co_return;
        }

        const auto lifetime = get_strong();
        const auto path = !files_[current_index_].path.empty()
            ? files_[current_index_].path
            : files_[current_index_].parsing_name;
        const bool is_directory =
            (files_[current_index_].attributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
        try
        {
            Windows::Storage::IStorageItem item{ nullptr };
            if (is_directory)
            {
                item = co_await Windows::Storage::StorageFolder::GetFolderFromPathAsync(path);
            }
            else
            {
                item = co_await Windows::Storage::StorageFile::GetFileFromPathAsync(path);
            }
            auto items = single_threaded_vector<Windows::Storage::IStorageItem>();
            items.Append(std::move(item));

            Windows::ApplicationModel::DataTransfer::DataPackage package;
            package.RequestedOperation(
                Windows::ApplicationModel::DataTransfer::DataPackageOperation::Copy);
            package.SetStorageItems(items);
            Windows::ApplicationModel::DataTransfer::Clipboard::SetContent(package);
            Windows::ApplicationModel::DataTransfer::Clipboard::Flush();
            show_copy_feedback(CopyPathIcon());
        }
        catch (const hresult_error& error)
        {
            glance::contracts::log_event(
                L"Copy file failed: " + std::wstring(error.message()));
        }
    }

    void MainWindow::show_copy_feedback(const FontIcon& icon)
    {
        if (copy_feedback_icon_ != nullptr)
        {
            copy_feedback_icon_.Glyph(copy_feedback_original_glyph_);
            copy_feedback_icon_.ClearValue(IconElement::ForegroundProperty());
        }
        copy_feedback_icon_ = icon;
        copy_feedback_original_glyph_ = icon.Glyph();
        icon.Glyph(L"\xE73E");
        icon.Foreground(Application::Current().Resources().Lookup(
            box_value(L"AccentTextFillColorPrimaryBrush")).as<Media::Brush>());
        if (copy_feedback_timer_ == nullptr)
        {
            copy_feedback_timer_ = DispatcherTimer();
            copy_feedback_timer_.Interval(std::chrono::milliseconds(1200));
            const auto weak = get_weak();
            copy_feedback_timer_.Tick([weak](IInspectable const&, IInspectable const&) {
                if (const auto self = weak.get())
                {
                    self->copy_feedback_timer_.Stop();
                    if (self->copy_feedback_icon_ != nullptr)
                    {
                        self->copy_feedback_icon_.Glyph(
                            self->copy_feedback_original_glyph_);
                        self->copy_feedback_icon_.ClearValue(
                            IconElement::ForegroundProperty());
                        self->copy_feedback_icon_ = nullptr;
                        self->copy_feedback_original_glyph_.clear();
                    }
                }
            });
        }
        copy_feedback_timer_.Stop();
        copy_feedback_timer_.Start();
    }

    void MainWindow::copy_text_to_clipboard(
        std::wstring_view text,
        std::wstring_view operation,
        const FontIcon& feedback_icon)
    {
        if (text.empty())
        {
            return;
        }
        try
        {
            Windows::ApplicationModel::DataTransfer::DataPackage package;
            package.SetText(hstring(text));
            Windows::ApplicationModel::DataTransfer::Clipboard::SetContent(package);
            Windows::ApplicationModel::DataTransfer::Clipboard::Flush();
            show_copy_feedback(feedback_icon);
        }
        catch (const hresult_error& error)
        {
            glance::contracts::log_event(
                std::wstring(operation) + L" failed: " + std::wstring(error.message()));
        }
    }

    void MainWindow::OpenFolderButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        if (current_index_ >= files_.size() || files_[current_index_].path.empty())
        {
            return;
        }
        std::wstring parameters = L"/select,\"" + files_[current_index_].path + L"\"";
        ShellExecuteW(nullptr, L"open", L"explorer.exe", parameters.c_str(), nullptr, SW_SHOWNORMAL);
    }

    void MainWindow::OpenDefaultButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        if (current_index_ >= files_.size())
        {
            return;
        }
        const auto& file = files_[current_index_];
        const auto& target = file.is_filesystem ? file.path : file.parsing_name;
        if (target.empty())
        {
            return;
        }
        ShellExecuteW(nullptr, L"open", target.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    }

    void MainWindow::OpenDefaultButton_RightTapped(
        IInspectable const&,
        RightTappedRoutedEventArgs const& args)
    {
        args.Handled(true);
        if (current_index_ >= files_.size() || files_[current_index_].path.empty() ||
            (files_[current_index_].attributes & FILE_ATTRIBUTE_DIRECTORY) != 0)
        {
            return;
        }
        const OPENASINFO open_as{
            files_[current_index_].path.c_str(),
            nullptr,
            OAIF_ALLOW_REGISTRATION | OAIF_EXEC };
        static_cast<void>(SHOpenWithDialog(window_, &open_as));
    }

    void MainWindow::LoadCloudFileButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        if (current_index_ >= files_.size() || files_[current_index_].path.empty())
        {
            return;
        }

        const HANDLE file = CreateFileW(
            files_[current_index_].path.c_str(),
            GENERIC_READ,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            nullptr,
            OPEN_EXISTING,
            FILE_ATTRIBUTE_NORMAL,
            nullptr);
        if (file == INVALID_HANDLE_VALUE)
        {
            ErrorText().Text(glance::app::localize_format(
                L"CloudLoadError", { std::to_wstring(GetLastError()) }));
            ErrorText().Visibility(Visibility::Visible);
            return;
        }
        CloseHandle(file);
        files_[current_index_].is_cloud_placeholder = false;
        LoadCloudFileButton().Visibility(Visibility::Collapsed);
        ErrorText().Visibility(Visibility::Collapsed);
        present_file(current_index_);
    }

    void MainWindow::cancel_format_identification() noexcept
    {
        if (format_identification_cancellation_) format_identification_cancellation_->store(true);
        format_identification_cancellation_.reset();
    }

    void MainWindow::update_generic_information()
    {
        const auto rows = GenericPropertiesRows();
        if (rows.Children().Size() != generic_file_information_.size() * 2)
        {
            rows.Children().Clear();
            rows.RowDefinitions().Clear();
            for (std::uint32_t index = 0; index < generic_file_information_.size(); ++index)
            {
                RowDefinition row;
                row.Height(GridLengthHelper::Auto());
                rows.RowDefinitions().Append(row);
                for (int column = 0; column < 2; ++column)
                {
                    TextBlock text;
                    text.FontSize(12);
                    text.TextWrapping(TextWrapping::Wrap);
                    text.IsTextSelectionEnabled(true);
                    if (column == 0)
                    {
                        text.MaxWidth(140);
                        text.Opacity(0.72);
                    }
                    Grid::SetRow(text, index);
                    Grid::SetColumn(text, column);
                    rows.Children().Append(text);
                }
            }
        }
        for (std::uint32_t index = 0; index < generic_file_information_.size(); ++index)
        {
            const auto& field = generic_file_information_[index];
            rows.Children().GetAt(index * 2).as<TextBlock>().Text(glance::app::localize(field.label_key));
            auto value = field.value;
            for (const auto& key : field.value_keys)
                value += (value.empty() ? L"" : L", ") + glance::app::localize(key);
            const auto text = rows.Children().GetAt(index * 2 + 1).as<TextBlock>();
            if (text.Text() != value) text.Text(value);
        }
        GenericPropertiesTitleText().Text(glance::app::localize(L"GenericPropertiesTitle"));
        GenericFormatTitleText().Text(glance::app::localize(L"IdentifiedFileFormat"));
        GenericHeaderTitleText().Text(glance::app::localize_format(L"GenericHeader", {std::to_wstring(generic_file_header_size_)}));
        GenericFormatInfoText().Text(format_identification_information_);
        GenericHeaderInfoText().Text(generic_file_header_);
        GenericPropertiesSection().Visibility(generic_file_information_.empty() ? Visibility::Collapsed : Visibility::Visible);
        GenericFormatSection().Visibility(format_identification_information_.empty() ? Visibility::Collapsed : Visibility::Visible);
        GenericHeaderSection().Visibility(generic_file_header_.empty() ? Visibility::Collapsed : Visibility::Visible);
        GenericFormatSeparator().Visibility(generic_file_information_.empty() ? Visibility::Collapsed : Visibility::Visible);
        GenericHeaderSeparator().Visibility(generic_file_information_.empty() && format_identification_information_.empty()
            ? Visibility::Collapsed : Visibility::Visible);
        GenericAdvancedInfoPanel().Visibility(generic_preview_preferences_.show_advanced_info && generic_file_information_ready_
            ? Visibility::Visible : Visibility::Collapsed);
    }

    fire_and_forget MainWindow::identify_format_async(std::wstring path, std::uint64_t generation)
    {
        cancel_format_identification();
        const auto cancellation = std::make_shared<std::atomic_bool>(false);
        format_identification_cancellation_ = cancellation;
        format_identification_information_ = glance::app::localize(L"FileFormatIdentifying");
        update_generic_information();
        const auto weak = get_weak();
        const auto dispatcher = DispatcherQueue();
        co_await resume_background();
        auto result = glance::app::identify_file_format(path, *cancellation);
        std::wstring supported_extension;
        for (const auto& candidate : result.candidates)
        {
            const std::wstring choices(candidate.extensions);
            std::size_t start{};
            while (start < choices.size() && supported_extension.empty() && !cancellation->load())
            {
                const auto end = choices.find(L';', start);
                const auto choice = choices.substr(start, end == std::wstring::npos ? end : end - start);
                if (choice.size() < 32 && choice.starts_with(L'.') && choice.find_first_of(L"\\/:*?\"<>| ") == std::wstring::npos)
                {
                    const auto kind = glance::app::resolve_preview_kind(L"preview" + choice);
                    if (kind != glance::app::PreviewKind::generic && (kind != glance::app::PreviewKind::component ||
                        glance::app::component_can_preview_as(path, choice))) supported_extension = choice;
                }
                if (end == std::wstring::npos) break;
                start = end + 1;
            }
        }
        static_cast<void>(dispatcher.TryEnqueue([weak, cancellation, generation, extension = std::move(supported_extension), result = std::move(result)] {
            const auto self = weak.get();
            if (!self || cancellation->load() || self->format_identification_cancellation_ != cancellation ||
                generation != self->content_generation_ || self->current_kind_ != glance::app::PreviewKind::generic) return;
            self->format_identification_cancellation_.reset();
            std::wstring text = result.status;
            std::wstring format_name;
            bool ambiguous{};
            for (const auto& candidate : result.candidates)
            {
                if (!text.empty()) text += L"\n\n";
                text += candidate.name;
                if (candidate.version[0]) text += L" · " + std::wstring(candidate.version);
                if (candidate.mime[0]) text += L"\n" + std::wstring(candidate.mime);
                if (candidate.extensions[0]) text += L"\n" + std::wstring(candidate.extensions);
                if (candidate.identifier[0]) text += L"\n" + std::wstring(candidate.identifier);
                if (candidate.basis[0]) text += L" · " + std::wstring(candidate.basis).substr(0, 120);
                if (format_name.empty()) format_name = candidate.name;
                else if (format_name != candidate.name) ambiguous = true;
            }
            if (text.empty()) text = glance::app::localize(L"FileFormatIdentificationFailed");
            self->format_identification_information_ = std::move(text);
            self->update_generic_information();
            if (extension.empty() || ambiguous || !self->effective_extension_.empty()) return;
            self->guessed_extension_ = std::move(extension);
            self->PreviewAsGuessedFormatButton().Visibility(Visibility::Visible);
            self->GenericPreviewActions().UpdateLayout();
            BOOL animations = TRUE;
            SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &animations, 0);
            if (!animations) return;
            using Microsoft::UI::Xaml::Hosting::ElementCompositionPreview;
            const auto button = ElementCompositionPreview::GetElementVisual(self->PreviewAsGuessedFormatButton());
            const auto fade = button.Compositor().CreateScalarKeyFrameAnimation();
            fade.Duration(std::chrono::milliseconds(140));
            fade.InsertKeyFrame(0, 0);
            fade.InsertKeyFrame(1, 1);
            button.StartAnimation(L"Opacity", fade);
        }));
    }

    void MainWindow::PreviewAsGuessedFormatButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        if (current_index_ >= files_.size() || guessed_extension_.empty() || current_kind_ != glance::app::PreviewKind::generic) return;
        const auto extension = guessed_extension_;
        present_file(current_index_, glance::app::resolve_preview_kind(L"preview" + extension), extension);
    }

    void MainWindow::GenericAdvancedInfoButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        if (current_kind_ != glance::app::PreviewKind::generic ||
            current_index_ >= files_.size())
        {
            return;
        }

        generic_preview_preferences_.show_advanced_info =
            GenericAdvancedInfoButton().IsChecked().Value();
        glance::app::save_generic_preview_preferences(generic_preview_preferences_);
        update_generic_information();
        if (!generic_preview_preferences_.show_advanced_info)
        {
            GenericAdvancedInfoPanel().Visibility(Visibility::Collapsed);
            return;
        }

        const auto& file = files_[current_index_];
        if (!file.path.empty() && !file.is_cloud_placeholder &&
            (file.attributes & FILE_ATTRIBUTE_DIRECTORY) == 0)
        {
            load_generic_file_info_async(file.path, content_generation_);
        }
    }

    std::wstring MainWindow::formatted_size(std::uint64_t size) const
    {
        constexpr std::array<const wchar_t*, 5> units{ L"B", L"KB", L"MB", L"GB", L"TB" };
        double value = static_cast<double>(size);
        std::size_t unit{};
        while (value >= 1024.0 && unit + 1 < units.size())
        {
            value /= 1024.0;
            ++unit;
        }
        std::wostringstream output;
        output.precision(unit == 0 ? 0 : 1);
        output << std::fixed << value << L' ' << units[unit];
        return output.str();
    }

    std::wstring MainWindow::formatted_time(std::uint64_t file_time) const
    {
        FILETIME utc{ static_cast<DWORD>(file_time), static_cast<DWORD>(file_time >> 32U) };
        FILETIME local{};
        SYSTEMTIME system_time{};
        if (!FileTimeToLocalFileTime(&utc, &local) || !FileTimeToSystemTime(&local, &system_time))
        {
            return glance::app::localize(L"UnknownTime");
        }
        wchar_t date[64]{};
        wchar_t time[64]{};
        GetDateFormatEx(LOCALE_NAME_USER_DEFAULT, DATE_SHORTDATE, &system_time, nullptr, date, 64, nullptr);
        GetTimeFormatEx(LOCALE_NAME_USER_DEFAULT, TIME_NOSECONDS, &system_time, nullptr, time, 64);
        return std::wstring(date) + L" " + time;
    }
}
