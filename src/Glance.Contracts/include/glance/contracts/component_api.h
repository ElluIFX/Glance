#pragma once

#include <windows.h>
#include <unknwn.h>

#include <cstddef>
#include <cstdint>

namespace glance::contracts::components
{
    inline constexpr std::uint32_t abi_version = 15;
    inline constexpr char get_api_export[] = "GlanceComponentGetApi";
    inline constexpr std::size_t component_id_capacity = 64;
    inline constexpr std::size_t target_app_version_capacity = 32;
    inline constexpr std::size_t display_name_capacity = 128;
    inline constexpr std::size_t status_detail_capacity = 256;
    inline constexpr std::size_t loading_text_capacity = 256;
    inline constexpr std::size_t preview_path_capacity = 32768;
    inline constexpr std::size_t preview_error_capacity = 256;
    inline constexpr std::uint32_t progressive_preview_api_version = 3;
    inline constexpr std::uint32_t web_preview_api_version = 2;
    inline constexpr std::uint32_t host_renderer_api_version = 2;
    inline constexpr std::uint32_t component_view_api_version = 2;
    inline constexpr GUID component_view_api_id{
        0xdd72b6a1, 0xf3a9, 0x42f2, {0xa6, 0x35, 0x73, 0x60, 0x36, 0xab, 0x90, 0x51}};
    inline constexpr std::uint32_t settings_contribution_api_version = 4;
    inline constexpr std::uint32_t file_directory_preview_api_version = 2;
    inline constexpr std::uint32_t image_metadata_api_version = 1;
    inline constexpr std::uint32_t information_provider_api_version = 4;
    inline constexpr std::uint32_t status_bar_shortcut_api_version = 3;
    inline constexpr std::size_t component_resource_path_capacity = 260;
    inline constexpr std::size_t resource_key_capacity = 256;
    inline constexpr std::uint32_t component_metadata_api_version = 1;
    inline constexpr GUID component_metadata_api_id{
        0x4496dd86, 0xf3d0, 0x49aa, {0xad, 0x10, 0x9c, 0x53, 0x58, 0xaa, 0xf4, 0xd8}};
    struct ComponentMetadataApi
    {
        std::uint32_t size{ sizeof(ComponentMetadataApi) };
        std::uint32_t version{ component_metadata_api_version };
        wchar_t summary_key[resource_key_capacity]{};
        wchar_t capabilities_key[resource_key_capacity]{};
        wchar_t dependencies_key[resource_key_capacity]{};
    };
    inline constexpr std::uint32_t webview_runtime_api_version = 1;
    inline constexpr GUID webview_runtime_api_id{
        0x689d8c1c, 0xc408, 0x4ba6, {0x9c, 0x88, 0x88, 0x41, 0x22, 0xd8, 0xa9, 0x45}};
    struct WebViewRuntimeApi
    {
        std::uint32_t size{ sizeof(WebViewRuntimeApi) };
        std::uint32_t version{ webview_runtime_api_version };
        BOOL(WINAPI* is_available)() noexcept{};
    };
    inline constexpr std::size_t web_resource_host_capacity = 64;
    inline constexpr std::size_t maximum_web_resource_mappings = 4;
    inline constexpr std::size_t maximum_web_localized_parameters = 8;
    inline constexpr std::size_t renderer_host_capacity = 260;
    inline constexpr std::size_t setting_id_capacity = 64;
    inline constexpr std::size_t setting_group_id_capacity = 64;
    inline constexpr std::size_t setting_text_capacity = 256;
    inline constexpr std::size_t setting_option_text_capacity = 64;
    inline constexpr std::size_t maximum_setting_options = 8;
    inline constexpr std::size_t file_directory_id_capacity = 64;
    inline constexpr std::size_t file_directory_text_capacity = 256;
    inline constexpr std::size_t maximum_file_directory_info_fields = 8;
    inline constexpr std::size_t maximum_file_directory_columns = 8;
    inline constexpr std::size_t contribution_id_capacity = 64;
    inline constexpr std::size_t contribution_text_capacity = 256;
    inline constexpr std::size_t maximum_status_bar_shortcuts = 8;
    inline constexpr std::size_t image_metadata_property_capacity = 128;
    inline constexpr std::size_t image_metadata_text_capacity = 512;
    inline constexpr std::size_t information_panel_value_capacity = 1024;
    inline constexpr std::size_t maximum_information_panel_arguments = 2;
    inline constexpr GUID progressive_preview_api_id{
        0xf9037d7d,
        0xe9e8,
        0x4065,
        { 0xa9, 0x47, 0x20, 0xe2, 0xae, 0xf2, 0xb8, 0x57 } };
    inline constexpr GUID web_preview_api_id{
        0x934213d4,
        0x840d,
        0x49f5,
        { 0xa7, 0xbc, 0x77, 0xe0, 0x2d, 0x49, 0xd6, 0x28 } };
    inline constexpr GUID host_renderer_api_id{
        0x3ce11f55,
        0x620e,
        0x4fc2,
        { 0x89, 0x41, 0x19, 0xd2, 0x39, 0x29, 0xe2, 0x66 } };
    inline constexpr GUID settings_contribution_api_id{
        0xd1ef7371,
        0x3b06,
        0x46a3,
        { 0xa1, 0xc0, 0xae, 0x40, 0x78, 0x3f, 0xf2, 0xdc } };
    inline constexpr GUID file_directory_preview_api_id{
        0xd350908d,
        0xc8dc,
        0x462f,
        { 0x95, 0x8a, 0xe1, 0x1f, 0xc7, 0xaf, 0xc1, 0xda } };
    inline constexpr GUID image_metadata_api_id{
        0xb9bfade4,
        0xdc6c,
        0x4dcc,
        { 0x81, 0x4b, 0x67, 0xe8, 0x3e, 0xf4, 0x36, 0x1b } };
    inline constexpr GUID information_provider_api_id{
        0x422e5648,
        0x8724,
        0x49a5,
        { 0x8f, 0xf4, 0xb3, 0xc4, 0xc1, 0x0e, 0x9f, 0x19 } };
    inline constexpr GUID status_bar_shortcut_api_id{
        0xa4b14761,
        0x38fc,
        0x43c3,
        { 0x89, 0xd5, 0x24, 0x71, 0x19, 0xb1, 0xdf, 0x79 } };

    enum class PreviewContentKind : std::uint32_t
    {
        none = 0,
        text = 1,
        image = 2,
        media = 3,
        document = 4,
        web = 5,
        directory = 6,
    };

    enum class PreviewContentFormat : std::uint32_t
    {
        none = 0,
        plain_text = 1,
        markdown = 2,
        image_file = 3,
        media_file = 4,
        pdf = 5,
        html = 6,
        file_directory = 7,
        native_surface = 8,
        component_view = 9,
    };

    enum class PrepareStatus : std::uint32_t
    {
        success = 0,
        unavailable = 1,
        failed = 2,
        cancelled = 3,
    };

    enum class GalleryMediaKind : std::uint32_t
    {
        none = 0,
        image = 1,
        video = 2,
        audio = 3,
    };

    enum class ImageMetadataValueKind : std::uint32_t
    {
        text = 0,
        unsigned_integer = 1,
        floating_point = 2,
        timestamp = 3,
    };

    enum class HealthSeverity : std::uint32_t
    {
        healthy = 0,
        warning = 1,
        error = 2,
    };

    enum class PreviewNoticeSeverity : std::uint32_t
    {
        informational = 0,
        warning = 1,
    };

    enum class PreviewColorScheme : std::uint32_t
    {
        light = 0,
        dark = 1,
    };

    enum class WebResourceAccessKind : std::uint32_t
    {
        deny_cors = 0,
        allow = 1,
    };

    enum class ComponentSettingKind : std::uint32_t
    {
        toggle = 1,
        choice = 2,
        number = 3,
    };

    enum class FileDirectoryPresentation : std::uint32_t
    {
        list = 0,
        tree = 1,
    };

    enum class FileDirectoryValueKind : std::uint32_t
    {
        none = 0,
        text = 1,
        unsigned_integer = 2,
        bytes = 3,
        timestamp = 4,
        ratio = 5,
    };

    enum class ComponentTextKind : std::uint32_t
    {
        literal = 0,
        resource_key = 1,
    };

    enum class InformationPanelEntryKind : std::uint32_t
    {
        section = 0,
        field = 1,
    };

    enum class FileDirectoryAlignment : std::uint32_t
    {
        left = 0,
        right = 1,
    };

    enum class FileDirectoryOpenStatus : std::uint32_t
    {
        ready = 0,
        password_required = 1,
        invalid_password = 2,
        failed = 3,
        cancelled = 4,
    };

    enum class StatusBarShortcutState : std::uint32_t
    {
        hidden = 0,
        ready = 1,
        setup_required = 2,
    };

    enum class StatusBarShortcutActivation : std::uint32_t
    {
        none = 0,
        toggle_hover_info = 1,
        set_native_media_view_mode = 3,
        request_dependency = 4,
    };

    using RegisterExtensionFunction = BOOL(WINAPI*)(
        void* context,
        const wchar_t* extension,
        GalleryMediaKind gallery_kind) noexcept;
    using RegisterRendererFunction = BOOL(WINAPI*)(
        void* context,
        PreviewContentKind kind,
        PreviewContentFormat format,
        const GUID* interface_id,
        std::uint32_t interface_version) noexcept;

    struct ComponentRegistrar
    {
        std::uint32_t size{ sizeof(ComponentRegistrar) };
        void* context{};
        RegisterExtensionFunction register_extension{};
        RegisterRendererFunction register_renderer{};
        BOOL(WINAPI* query_host_interface)(const GUID*, std::uint32_t minimum_version, void**) noexcept{};
    };

    struct ComponentRegistration
    {
        std::uint32_t size{ sizeof(ComponentRegistration) };
        wchar_t component_id[component_id_capacity]{};
        wchar_t target_app_version[target_app_version_capacity]{};
        wchar_t resource_path[component_resource_path_capacity]{};
        PreviewContentKind preferred_kind{ PreviewContentKind::none };
        PreviewContentFormat preferred_format{ PreviewContentFormat::none };
        BOOL exclude_right_click_navigation{ FALSE };
    };

    struct ComponentStatusResult
    {
        std::uint32_t size{ sizeof(ComponentStatusResult) };
        HealthSeverity severity{ HealthSeverity::error };
        std::uint32_t code{};
        std::uint64_t capability_mask{};
        wchar_t display_name_key[display_name_capacity]{};
        // Contains detail_key_count consecutive null-terminated resource keys.
        wchar_t detail_key[status_detail_capacity]{};
        std::uint32_t detail_key_count{ 1 };
    };

    struct ComponentLoadingTextResult
    {
        std::uint32_t size{ sizeof(ComponentLoadingTextResult) };
        wchar_t key[loading_text_capacity]{};
    };

    struct PreviewNoticeResult
    {
        std::uint32_t size{ sizeof(PreviewNoticeResult) };
        PreviewNoticeSeverity severity{ PreviewNoticeSeverity::informational };
        std::uint32_t duration_ms{};
        wchar_t text_key[loading_text_capacity]{};
    };

    struct PreparedPreview
    {
        std::uint32_t size{ sizeof(PreparedPreview) };
        PreviewContentKind kind{ PreviewContentKind::none };
        PreviewContentFormat format{ PreviewContentFormat::none };
        std::uint64_t lease_token{};
        wchar_t path[preview_path_capacity]{};
        wchar_t error_key[preview_error_capacity]{};
        PreviewNoticeResult notice;
    };

    struct PreviewPreparationOptions
    {
        std::uint32_t size{ sizeof(PreviewPreparationOptions) };
        std::uint32_t maximum_dimension{ 4096 };
        wchar_t effective_extension[32]{};
    };

    struct WebPreviewOptions
    {
        std::uint32_t size{ sizeof(WebPreviewOptions) };
        PreviewColorScheme color_scheme{ PreviewColorScheme::light };
    };

    struct WebResourceMapping
    {
        wchar_t host_name[web_resource_host_capacity]{};
        wchar_t folder_path[preview_path_capacity]{};
        WebResourceAccessKind access_kind{ WebResourceAccessKind::deny_cors };
    };

    struct WebLocalizedParameter
    {
        wchar_t name[web_resource_host_capacity]{};
        wchar_t resource_key[resource_key_capacity]{};
    };

    struct WebPreviewDescriptor
    {
        std::uint32_t size{ sizeof(WebPreviewDescriptor) };
        wchar_t navigation_uri[preview_path_capacity]{};
        std::uint32_t mapping_count{};
        WebResourceMapping mappings[maximum_web_resource_mappings]{};
        std::uint32_t localized_parameter_count{};
        WebLocalizedParameter localized_parameters[maximum_web_localized_parameters]{};
    };

    enum class PreviewHostProtocol : std::uint32_t
    {
        paged_document = 1,
        native_document = 2,
        native_media = 3,
    };

    struct RendererHostDescriptor
    {
        std::uint32_t size{ sizeof(RendererHostDescriptor) };
        wchar_t host_executable[renderer_host_capacity]{};
    };

    struct ComponentSettingOption
    {
        std::int64_t value{};
        wchar_t text_key[setting_option_text_capacity]{};
    };

    struct SettingsItemState
    {
        std::uint32_t size{ sizeof(SettingsItemState) };
        BOOL visible{ TRUE };
        BOOL enabled{ TRUE };
        BOOL busy{};
        wchar_t description_key[setting_text_capacity]{};
        std::uint32_t argument_count{};
        wchar_t arguments[4][setting_text_capacity]{};
    };

    struct ComponentSettingDescriptor
    {
        std::uint32_t size{ sizeof(ComponentSettingDescriptor) };
        wchar_t setting_id[setting_id_capacity]{};
        wchar_t parent[setting_id_capacity]{};
        wchar_t label_key[setting_text_capacity]{};
        wchar_t description_key[setting_text_capacity]{};
        wchar_t enabled_description_key[setting_text_capacity]{};
        wchar_t disabled_description_key[setting_text_capacity]{};
        ComponentSettingKind kind{ ComponentSettingKind::choice };
        std::int64_t default_value{};
        std::uint32_t option_count{};
        ComponentSettingOption options[maximum_setting_options]{};
        wchar_t row_id[setting_group_id_capacity]{};
        wchar_t row_title_key[setting_text_capacity]{};
        std::int64_t minimum_value{};
        std::int64_t maximum_value{};
        std::int64_t small_change{ 1 };
        std::uint32_t decimal_places{};
        wchar_t icon[8]{};
        BOOL (WINAPI* query_state)(const wchar_t* setting_id, SettingsItemState* state) noexcept{};
    };

    struct FileDirectoryValue
    {
        FileDirectoryValueKind kind{ FileDirectoryValueKind::none };
        std::uint64_t unsigned_value{};
        double ratio_value{};
        ComponentTextKind text_kind{ ComponentTextKind::literal };
        const wchar_t* text{};
    };

    struct FileDirectoryInfoField
    {
        wchar_t id[file_directory_id_capacity]{};
        wchar_t label_key[file_directory_text_capacity]{};
        FileDirectoryValueKind kind{ FileDirectoryValueKind::none };
        std::uint64_t unsigned_value{};
        double ratio_value{};
        ComponentTextKind text_kind{ ComponentTextKind::literal };
        wchar_t text[file_directory_text_capacity]{};
    };

    struct FileDirectoryColumnDescriptor
    {
        wchar_t id[file_directory_id_capacity]{};
        wchar_t title_key[file_directory_text_capacity]{};
        FileDirectoryValueKind kind{ FileDirectoryValueKind::text };
        FileDirectoryAlignment alignment{ FileDirectoryAlignment::left };
        std::uint32_t width{};
        BOOL sortable{};
    };

    struct FileDirectoryDescriptor
    {
        std::uint32_t size{ sizeof(FileDirectoryDescriptor) };
        FileDirectoryPresentation presentation{ FileDirectoryPresentation::tree };
        std::uint32_t info_field_count{};
        FileDirectoryInfoField info_fields[maximum_file_directory_info_fields]{};
        std::uint32_t column_count{};
        FileDirectoryColumnDescriptor columns[maximum_file_directory_columns]{};
        BOOL truncated{};
        BOOL depth_limited{};
    };

    struct FileDirectoryEntry
    {
        std::uint64_t node_id{};
        BOOL is_folder{};
        BOOL has_children{};
        const wchar_t* name{};
        const wchar_t* icon_key{};
        std::uint32_t value_count{};
        const FileDirectoryValue* values{};
    };

    struct HoverInfoTextSink
    {
        std::uint32_t size{ sizeof(HoverInfoTextSink) };
        void* context{};
        BOOL(WINAPI* append)(
            void* context,
            const wchar_t* text,
            std::uint32_t length) noexcept{};
        BOOL(WINAPI* is_cancelled)(void* context) noexcept{};
    };

    struct InformationPanelText
    {
        ComponentTextKind kind{ ComponentTextKind::resource_key };
        wchar_t value[information_panel_value_capacity]{};
        std::uint32_t argument_count{};
        wchar_t arguments[maximum_information_panel_arguments]
            [contribution_text_capacity]{};
    };

    struct InformationPanelEntry
    {
        std::uint32_t size{ sizeof(InformationPanelEntry) };
        InformationPanelEntryKind kind{ InformationPanelEntryKind::field };
        InformationPanelText label;
        InformationPanelText value;
    };

    struct InformationPanelSink
    {
        std::uint32_t size{ sizeof(InformationPanelSink) };
        void* context{};
        BOOL(WINAPI* append)(
            void* context,
            const InformationPanelEntry* entry) noexcept{};
        BOOL(WINAPI* is_cancelled)(void* context) noexcept{};
    };

    struct ImageMetadataEntry
    {
        std::uint32_t size{ sizeof(ImageMetadataEntry) };
        wchar_t canonical_name[image_metadata_property_capacity]{};
        ImageMetadataValueKind value_kind{ ImageMetadataValueKind::text };
        std::uint64_t unsigned_value{};
        double floating_point{};
        FILETIME timestamp{};
        wchar_t text[image_metadata_text_capacity]{};
    };

    struct ImageMetadataSink
    {
        std::uint32_t size{ sizeof(ImageMetadataSink) };
        void* context{};
        BOOL(WINAPI* append)(
            void* context,
            const ImageMetadataEntry* entry) noexcept{};
        BOOL(WINAPI* is_cancelled)(void* context) noexcept{};
    };

    struct StatusBarShortcutDescriptor
    {
        std::uint32_t size{ sizeof(StatusBarShortcutDescriptor) };
        wchar_t shortcut_id[contribution_id_capacity]{};
        PreviewContentKind target_kind{ PreviewContentKind::none };
        PreviewContentFormat target_format{ PreviewContentFormat::none };
        std::uint32_t order{};
        std::uint32_t fluent_icon_glyph{};
        wchar_t tooltip_key[contribution_text_capacity]{};
        BOOL initially_checked{};
    };

    struct StatusBarShortcutActivationResult
    {
        std::uint32_t size{ sizeof(StatusBarShortcutActivationResult) };
        StatusBarShortcutActivation activation{ StatusBarShortcutActivation::none };
        BOOL checked{};
        wchar_t hover_info_id[contribution_id_capacity]{};
        wchar_t dependency_id[contribution_id_capacity]{};
        wchar_t loading_text_key[contribution_text_capacity]{};
    };


    using AppendFileDirectoryEntryFunction = BOOL(WINAPI*)(
        void* context,
        const FileDirectoryEntry* entry) noexcept;

    struct FileDirectoryEntrySink
    {
        std::uint32_t size{ sizeof(FileDirectoryEntrySink) };
        void* context{};
        AppendFileDirectoryEntryFunction append{};
    };

    using InitializeFunction = BOOL(WINAPI*)(
        const ComponentRegistrar* registrar,
        ComponentRegistration* registration) noexcept;
    using QueryStatusFunction = BOOL(WINAPI*)(ComponentStatusResult* result) noexcept;
    using QueryLoadingTextFunction = BOOL(WINAPI*)(
        const wchar_t* path,
        ComponentLoadingTextResult* result) noexcept;
    using CanPreviewFunction = BOOL(WINAPI*)(const wchar_t* path) noexcept;
    struct PreviewCancellation
    {
        void* context{};
        BOOL(WINAPI* is_cancelled)(void* context) noexcept {};
    };

    using PreparePreviewFunction = PrepareStatus(WINAPI*)(
        const wchar_t* path,
        const PreviewPreparationOptions* options,
        const PreviewCancellation* cancellation,
        PreparedPreview* preview) noexcept;
    using ReleasePreviewFunction = void(WINAPI*)(std::uint64_t lease_token) noexcept;
    using CanRefinePreviewFunction = BOOL(WINAPI*)(
        std::uint64_t lease_token) noexcept;
    using QueryRefinementTextFunction = BOOL(WINAPI*)(
        std::uint64_t lease_token,
        ComponentLoadingTextResult* result) noexcept;
    using PrepareRefinedPreviewFunction = PrepareStatus(WINAPI*)(
        std::uint64_t lease_token,
        const PreviewPreparationOptions* options,
        const PreviewCancellation* cancellation,
        PreparedPreview* preview) noexcept;
    using QueryWebPreviewFunction = BOOL(WINAPI*)(
        std::uint64_t lease_token,
        const WebPreviewOptions* options,
        WebPreviewDescriptor* descriptor) noexcept;
    using QueryRendererHostFunction = BOOL(WINAPI*)(
        PreviewHostProtocol protocol,
        RendererHostDescriptor* descriptor) noexcept;
    using OpenFileDirectoryFunction = FileDirectoryOpenStatus(WINAPI*)(
        std::uint64_t lease_token,
        const wchar_t* password,
        FileDirectoryDescriptor* descriptor) noexcept;
    using EnumerateFileDirectoryChildrenFunction = BOOL(WINAPI*)(
        std::uint64_t lease_token,
        std::uint64_t parent_node_id,
        std::uint32_t offset,
        std::uint32_t limit,
        const FileDirectoryEntrySink* sink,
        std::uint32_t* returned,
        std::uint32_t* total) noexcept;
    using QueryImageMetadataFunction = BOOL(WINAPI*)(
        std::uint64_t lease_token,
        const ImageMetadataSink* sink) noexcept;
    using QueryHoverInfoFunction = PrepareStatus(WINAPI*)(
        const wchar_t* hover_info_id,
        const wchar_t* path,
        const InformationPanelSink* sink) noexcept;
    using EnumerateStatusBarShortcutsFunction = BOOL(WINAPI*)(
        StatusBarShortcutDescriptor* descriptors,
        std::uint32_t capacity,
        std::uint32_t* count) noexcept;
    using QueryStatusBarShortcutStateFunction = StatusBarShortcutState(WINAPI*)(
        const wchar_t* shortcut_id,
        const wchar_t* path,
        PreviewContentKind kind,
        PreviewContentFormat format) noexcept;
    using ActivateStatusBarShortcutFunction = BOOL(WINAPI*)(
        const wchar_t* shortcut_id,
        const wchar_t* path,
        BOOL requested_checked,
        StatusBarShortcutActivationResult* result) noexcept;
    using QueryStatusBarShortcutDataFunction = PrepareStatus(WINAPI*)(
        const wchar_t* shortcut_id,
        const wchar_t* path,
        const HoverInfoTextSink* sink) noexcept;
    using QueryInterfaceFunction = BOOL(WINAPI*)(
        const GUID* interface_id,
        std::uint32_t minimum_version,
        void** interface_pointer) noexcept;
    using ShutdownFunction = void(WINAPI*)() noexcept;



    struct ProgressivePreviewApi
    {
        std::uint32_t size{ sizeof(ProgressivePreviewApi) };
        std::uint32_t version{ progressive_preview_api_version };
        CanRefinePreviewFunction can_refine{};
        QueryRefinementTextFunction query_refinement_text{};
        PrepareRefinedPreviewFunction prepare_refined_preview{};
        BOOL refine_on_zoom{};
    };

    struct WebPreviewApi
    {
        std::uint32_t size{ sizeof(WebPreviewApi) };
        std::uint32_t version{ web_preview_api_version };
        QueryWebPreviewFunction query_preview{};
    };

    struct HostRendererApi
    {
        std::uint32_t size{ sizeof(HostRendererApi) };
        std::uint32_t version{ host_renderer_api_version };
        QueryRendererHostFunction query_host{};
    };

    enum class ComponentViewState : std::uint32_t
    {
        loading,
        ready,
        failed,
    };

    struct ComponentViewHost
    {
        std::uint32_t size{sizeof(ComponentViewHost)};
        HWND owner{};
        std::uint64_t preview_token{};
        std::uint64_t generation{};
        void* context{};
        void (WINAPI* state_changed)(void* context, std::uint64_t generation,
            ComponentViewState state) noexcept{};
    };

    // All calls and state notifications run on the application's XAML UI thread.
    // Copy the host context during create; never notify after close returns.
    // The returned object is an
    // AddRef'd Microsoft.UI.Xaml.FrameworkElement using the application's WinUI version.
    // Detach and release the element before closing its session. Components own all
    // background work and must cancel it when close is called.
    struct ComponentViewApi
    {
        std::uint32_t size{sizeof(ComponentViewApi)};
        std::uint32_t version{component_view_api_version};
        HRESULT (WINAPI* create)(const wchar_t* path, const wchar_t* language, const ComponentViewHost* host,
                             IUnknown** element, std::uint64_t* session) noexcept{};
        void (WINAPI* set_language)(std::uint64_t session, const wchar_t* language) noexcept{};
        void (WINAPI* close)(std::uint64_t session) noexcept{};
    };

    struct SettingsContributionApi
    {
        std::uint32_t size{ sizeof(SettingsContributionApi) };
        std::uint32_t version{ settings_contribution_api_version };
        BOOL (WINAPI* register_settings)(const struct SettingsRegistrar* registrar) noexcept{};
    };

    struct SettingsPageDescriptor
    {
        std::uint32_t size{ sizeof(SettingsPageDescriptor) };
        wchar_t id[setting_id_capacity]{};
        wchar_t name_key[setting_text_capacity]{};
        wchar_t description_key[setting_text_capacity]{};
        wchar_t icon[8]{};
        BOOL bottom{};
    };

    struct SettingsSectionDescriptor
    {
        std::uint32_t size{ sizeof(SettingsSectionDescriptor) };
        wchar_t id[setting_id_capacity]{};
        wchar_t page[setting_id_capacity]{};
        wchar_t name_key[setting_text_capacity]{};
        wchar_t description_key[setting_text_capacity]{};
    };

    struct SettingsViewHost
    {
        std::uint32_t size{ sizeof(SettingsViewHost) };
        void* context{};
        std::int64_t (WINAPI* read_value)(void*, const wchar_t* id, std::int64_t fallback) noexcept{};
        BOOL (WINAPI* write_value)(void*, const wchar_t* id, std::int64_t value) noexcept{};
        void (WINAPI* refresh)(void*) noexcept{};
    };

    struct SettingsCustomItemDescriptor
    {
        std::uint32_t size{ sizeof(SettingsCustomItemDescriptor) };
        wchar_t id[setting_id_capacity]{};
        wchar_t parent[setting_id_capacity]{};
        HRESULT (WINAPI* create)(const wchar_t* language, const SettingsViewHost* host,
            IUnknown** element, std::uint64_t* session) noexcept{};
        void (WINAPI* refresh)(std::uint64_t session, const wchar_t* language) noexcept{};
        void (WINAPI* close)(std::uint64_t session) noexcept{};
    };

    struct SettingsRegistrar
    {
        std::uint32_t size{ sizeof(SettingsRegistrar) };
        void* context{};
        BOOL (WINAPI* register_page)(void*, const SettingsPageDescriptor*) noexcept{};
        BOOL (WINAPI* register_section)(void*, const SettingsSectionDescriptor*) noexcept{};
        BOOL (WINAPI* register_item)(void*, const ComponentSettingDescriptor*) noexcept{};
        BOOL (WINAPI* register_custom_item)(void*, const SettingsCustomItemDescriptor*) noexcept{};
    };

    struct FileDirectoryPreviewApi
    {
        std::uint32_t size{ sizeof(FileDirectoryPreviewApi) };
        std::uint32_t version{ file_directory_preview_api_version };
        OpenFileDirectoryFunction open{};
        EnumerateFileDirectoryChildrenFunction enumerate_children{};
    };

    struct ImageMetadataApi
    {
        std::uint32_t size{ sizeof(ImageMetadataApi) };
        std::uint32_t version{ image_metadata_api_version };
        QueryImageMetadataFunction query_metadata{};
    };

    struct FileFormatCandidate
    {
        wchar_t name[256]{};
        wchar_t version[128]{};
        wchar_t mime[128]{};
        wchar_t identifier[64]{};
        wchar_t basis[512]{};
        wchar_t extensions[512]{};
    };

    struct FileFormatSink
    {
        void* context{};
        BOOL(WINAPI* append)(void*, const FileFormatCandidate*) noexcept{};
    };

    struct InformationProviderApi
    {
        std::uint32_t size{ sizeof(InformationProviderApi) };
        std::uint32_t version{ information_provider_api_version };
        QueryHoverInfoFunction query_info{};
        QueryStatusBarShortcutDataFunction query_json{};
        PrepareStatus(WINAPI* identify_format)(const wchar_t*, const PreviewCancellation*,
            const InformationPanelSink*, const FileFormatSink*) noexcept{};
    };

    struct StatusBarShortcutApi
    {
        std::uint32_t size{ sizeof(StatusBarShortcutApi) };
        std::uint32_t version{ status_bar_shortcut_api_version };
        EnumerateStatusBarShortcutsFunction enumerate_shortcuts{};
        QueryStatusBarShortcutStateFunction query_state{};
        ActivateStatusBarShortcutFunction activate{};
    };

    struct ComponentApi
    {
        std::uint32_t size{ sizeof(ComponentApi) };
        std::uint32_t abi{ abi_version };
        InitializeFunction initialize{};
        QueryStatusFunction query_status{};
        QueryLoadingTextFunction query_loading_text{};
        CanPreviewFunction can_preview{};
        BOOL(WINAPI* can_preview_as)(const wchar_t*, const PreviewPreparationOptions*) noexcept{};
        PreparePreviewFunction prepare_preview{};
        ReleasePreviewFunction release_preview{};
        QueryInterfaceFunction query_interface{};
        ShutdownFunction shutdown{};
    };

    using GetApiFunction = BOOL(WINAPI*)(
        std::uint32_t host_abi,
        ComponentApi* api) noexcept;
}
