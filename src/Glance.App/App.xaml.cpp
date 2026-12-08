#include "pch.h"
#include "glance/contracts/maintenance.h"
#include "App.xaml.h"
#include "access_setup.h"
#include "appearance_preferences.h"
#include "localization.h"
#include "MainWindow.xaml.h"
#include "component_loader.h"
#include "dependencies/dependency_service.h"
#include "resource.h"
#include "SettingsWindow.xaml.h"
#include "startup_registration.h"
#include "glance/contracts/access_runtime.h"
#include "update_checker.h"
#include "webview_availability.h"
#include "glance/contracts/diagnostics.h"
#include "../version.h"

#include <shellapi.h>
#include <tlhelp32.h>
#include <microsoft.ui.xaml.window.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <optional>

using namespace winrt;
using namespace Microsoft::UI::Xaml;
namespace Controls = Microsoft::UI::Xaml::Controls;
namespace Media = Microsoft::UI::Xaml::Media;

namespace
{
    std::optional<std::vector<std::uint8_t>> decode_hex(std::wstring_view text)
    {
        if ((text.size() & 1U) != 0)
        {
            return std::nullopt;
        }
        const auto digit = [](wchar_t value) -> std::optional<std::uint8_t> {
            if (value >= L'0' && value <= L'9')
            {
                return static_cast<std::uint8_t>(value - L'0');
            }
            if (value >= L'a' && value <= L'f')
            {
                return static_cast<std::uint8_t>(value - L'a' + 10);
            }
            return std::nullopt;
        };
        std::vector<std::uint8_t> result(text.size() / 2U);
        for (std::size_t index = 0; index < result.size(); ++index)
        {
            const auto high = digit(text[index * 2U]);
            const auto low = digit(text[index * 2U + 1U]);
            if (!high || !low)
            {
                return std::nullopt;
            }
            result[index] = static_cast<std::uint8_t>((*high << 4U) | *low);
        }
        return result;
    }

    std::filesystem::path executable_directory()
    {
        std::wstring path(32768, L'\0');
        const DWORD length = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
        path.resize(length);
        return std::filesystem::path(path).parent_path();
    }

    std::vector<std::wstring> command_line_arguments()
    {
        int count{};
        LPWSTR* raw = CommandLineToArgvW(GetCommandLineW(), &count);
        if (raw == nullptr)
        {
            return {};
        }
        std::vector<std::wstring> result;
        result.reserve(count > 1 ? static_cast<std::size_t>(count - 1) : 0U);
        for (int index = 1; index < count; ++index)
        {
            result.emplace_back(raw[index]);
        }
        LocalFree(raw);
        return result;
    }

    std::wstring executable_path()
    {
        std::wstring path(32768, L'\0');
        const DWORD length = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
        if (length == 0 || length >= path.size())
        {
            return {};
        }
        path.resize(length);
        return path;
    }

    bool paths_equal(std::wstring_view left, std::wstring_view right) noexcept
    {
        return CompareStringOrdinal(
                   left.data(),
                   static_cast<int>(left.size()),
                   right.data(),
                   static_cast<int>(right.size()),
                   TRUE) == CSTR_EQUAL;
    }

    std::optional<std::uint64_t> parse_u64(const winrt::hstring& text)
    {
        errno = 0;
        wchar_t* end{};
        const auto value = std::wcstoull(text.c_str(), &end, 10);
        if (errno == ERANGE || end == text.c_str() || *end != L'\0')
        {
            return std::nullopt;
        }
        return value;
    }

    bool signal_existing_instance_shutdown() noexcept
    {
        const HANDLE event = OpenEventW(
            EVENT_MODIFY_STATE,
            FALSE,
            L"Local\\Glance.Shutdown");
        if (event == nullptr)
        {
            return GetLastError() == ERROR_FILE_NOT_FOUND;
        }
        const bool signaled = SetEvent(event) != FALSE;
        CloseHandle(event);
        return signaled;
    }

    std::uint64_t unix_time_now() noexcept
    {
        return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::seconds>(
            std::chrono::system_clock::now().time_since_epoch()).count());
    }

    HANDLE open_supervised_process(DWORD process_id) noexcept
    {
        HANDLE process = OpenProcess(
            SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_TERMINATE,
            FALSE,
            process_id);
        if (process == nullptr)
        {
            process = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, process_id);
        }
        return process;
    }

    HANDLE find_process_by_path(const std::filesystem::path& expected_path, DWORD& process_id) noexcept
    {
        const HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
        if (snapshot == INVALID_HANDLE_VALUE)
        {
            return nullptr;
        }

        DWORD current_session{};
        static_cast<void>(ProcessIdToSessionId(GetCurrentProcessId(), &current_session));
        PROCESSENTRY32W entry{ sizeof(PROCESSENTRY32W) };
        HANDLE result{};
        if (Process32FirstW(snapshot, &entry))
        {
            do
            {
                DWORD session{};
                if (!ProcessIdToSessionId(entry.th32ProcessID, &session) || session != current_session)
                {
                    continue;
                }
                HANDLE process = open_supervised_process(entry.th32ProcessID);
                if (process == nullptr)
                {
                    continue;
                }
                std::wstring path(32768, L'\0');
                DWORD length = static_cast<DWORD>(path.size());
                if (QueryFullProcessImageNameW(process, 0, path.data(), &length))
                {
                    path.resize(length);
                    if (paths_equal(path, expected_path.wstring()))
                    {
                        result = process;
                        process_id = entry.th32ProcessID;
                        break;
                    }
                }
                CloseHandle(process);
            } while (Process32NextW(snapshot, &entry));
        }
        CloseHandle(snapshot);
        return result;
    }
}

namespace winrt::Glance::App::implementation
{
    App::App()
        : pipe_client_(
              [this](auto type, auto flags, auto payload) {
                  handle_pipe_message(type, flags, std::move(payload));
              },
              [this](bool connected) { handle_connection_changed(connected); }),
          core_network_client_(
              [this](auto type, auto payload) { return pipe_client_.send(type, payload); },
              [this](auto result) { handle_automatic_update_result(std::move(result)); })
    {
        glance::app::dependencies::configure_downloader([this](const auto& request, const auto& cancelled, const auto& progress) {
            return core_network_client_.download(request, cancelled, progress);
        });
        Input::FocusManager::GettingFocus([](IInspectable const&, Input::GettingFocusEventArgs const& args) {
            if (const auto button = args.NewFocusedElement().try_as<Controls::Primitives::ButtonBase>())
            {
                button.IsTabStop(false);
                button.AllowFocusOnInteraction(false);
                static_cast<void>(args.TryCancel());
            }
        });
        UnhandledException([](IInspectable const&, UnhandledExceptionEventArgs const& event)
        {
            glance::contracts::log_event(
                L"WinUI unhandled exception: " + std::wstring(event.Message()));
        });
        GUID session{};
        check_hresult(CoCreateGuid(&session));
        std::memcpy(&next_instance_id_, &session, sizeof(next_instance_id_));
        next_instance_id_ = (next_instance_id_ & 0x7fffffffffffffffULL) | 1;
        cli_session_id_ = std::to_wstring(next_instance_id_);
#if defined _DEBUG && !defined DISABLE_XAML_GENERATED_BREAK_ON_UNHANDLED_EXCEPTION
        UnhandledException([](IInspectable const&, UnhandledExceptionEventArgs const& event)
        {
            if (IsDebuggerPresent())
            {
                const auto message = event.Message();
                static_cast<void>(message);
                __debugbreak();
            }
        });
#endif
    }

    App::~App()
    {
        shutting_down_.store(true, std::memory_order_release);
        core_network_client_.disconnect();
        glance::app::dependencies::shutdown();
        command_server_.reset();
        pipe_client_.stop();
        close_core_process();
        if (shutdown_event_ != nullptr)
        {
            CloseHandle(shutdown_event_);
            shutdown_event_ = nullptr;
        }
        if (instance_mutex_ != nullptr)
        {
            CloseHandle(instance_mutex_);
            instance_mutex_ = nullptr;
        }
    }

    void App::OnLaunched(LaunchActivatedEventArgs const&)
    {
        for (const auto& argument : command_line_arguments())
        {
            if (argument == L"--set-startup=enabled")
            {
                ExitProcess(glance::app::set_launch_at_sign_in(true) ? 0 : 1);
            }
            if (argument == L"--set-startup=disabled")
            {
                ExitProcess(glance::app::set_launch_at_sign_in(false) ? 0 : 1);
            }
            if (argument == L"--cleanup-startup")
            {
                const auto path = executable_path();
                ExitProcess(!path.empty() && glance::app::cleanup_launch_at_sign_in(path) ? 0 : 1);
            }
            if (argument == L"--shutdown")
            {
                ExitProcess(signal_existing_instance_shutdown() ? 0 : 1);
            }
        }

        glance::contracts::initialize_diagnostics(L"Glance.App");
        instance_mutex_ = CreateMutexW(nullptr, FALSE, L"Local\\Glance.App");
        if (instance_mutex_ == nullptr)
        {
            Microsoft::UI::Xaml::Application::Current().Exit();
            return;
        }
        const bool duplicate_instance = GetLastError() == ERROR_ALREADY_EXISTS;
        dispatcher_ = Microsoft::UI::Dispatching::DispatcherQueue::GetForCurrentThread();
        if (!duplicate_instance && glance::contracts::storage::portable)
        {
            try
            {
                const auto application = glance::contracts::storage::application_directory();
                if (glance::contracts::maintenance::recovery_required(application))
                {
                    glance::contracts::maintenance::launch_worker(application);
                    Application::Current().Exit(); return;
                }
                glance::contracts::maintenance::recover(application);
                glance::contracts::storage::Snapshot snapshot;
                check_hresult(HRESULT_FROM_WIN32(glance::contracts::storage::settings().snapshot(snapshot)));
                const auto data = glance::contracts::storage::data_directory();
                std::filesystem::create_directories(data);
                const auto probe = data / (L".write-check-" + std::to_wstring(GetCurrentProcessId()));
                const HANDLE file = CreateFileW(probe.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                    FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
                if (file == INVALID_HANDLE_VALUE) throw hresult_error(HRESULT_FROM_WIN32(GetLastError()));
                CloseHandle(file);
            }
            catch (const std::system_error& error)
            {
                if (error.code().value() == ERROR_BUSY)
                {
                    Application::Current().Exit(); return;
                }
                MessageBoxW(nullptr, glance::app::localize_format(L"StorageUnavailableMessage", {hresult_error(HRESULT_FROM_WIN32(error.code().value())).message()}).c_str(),
                    glance::app::localize(L"StorageUnavailableTitle").c_str(), MB_OK | MB_ICONERROR);
                Application::Current().Exit(); return;
            }
            catch (const hresult_error& error)
            {
                MessageBoxW(nullptr, glance::app::localize_format(L"StorageUnavailableMessage", {error.message()}).c_str(),
                    glance::app::localize(L"StorageUnavailableTitle").c_str(), MB_OK | MB_ICONERROR);
                Application::Current().Exit(); return;
            }
            catch (...)
            {
                MessageBoxW(nullptr, glance::app::localize_format(L"StorageUnavailableMessage", {hresult_error(HRESULT_FROM_WIN32(ERROR_INVALID_DATA)).message()}).c_str(),
                    glance::app::localize(L"StorageUnavailableTitle").c_str(), MB_OK | MB_ICONERROR);
                Application::Current().Exit(); return;
            }
        }
        const auto appearance = glance::app::load_appearance_preferences();
        if (!duplicate_instance)
        {
            glance::app::initialize_webview_availability();
            glance::app::initialize_components();
        }
        glance::app::apply_ui_language(appearance.language);
        glance::app::apply_accent_resources(appearance);
        if (duplicate_instance)
        {
            show_duplicate_instance_notice();
            return;
        }
        shutdown_event_ = CreateEventW(nullptr, TRUE, FALSE, L"Local\\Glance.Shutdown");
        if (shutdown_event_ != nullptr)
        {
            ResetEvent(shutdown_event_);
        }

        glance::app::dependencies::register_media_dependency();
        glance::app::dependencies::migrate_legacy_installations();
        glance::contracts::log_event(L"Creating the initial preview window.");
        create_active_window();
        glance::contracts::log_event(L"Creating the notification area icon.");
        tray_icon_ = std::make_unique<glance::app::TrayIcon>();
        if (!tray_icon_->create(
                GetModuleHandleW(nullptr),
                [this] { show_settings(); },
                [this] { exit_application(); }))
        {
            tray_icon_.reset();
            show_settings();
        }
        ensure_core_started();
        glance::contracts::log_event(L"Starting the Core pipe client.");
        static_cast<void>(pipe_client_.start());
        start_core_watchdog();
        command_server_ = std::make_unique<glance::app::CommandServer>(
            [this](std::string payload, HANDLE cancelled, HANDLE connection) {
                return handle_cli_request(std::move(payload), cancelled, connection);
            },
            [this](std::string_view response) {
                const auto result = Windows::Data::Json::JsonObject::Parse(to_hstring(response));
                const auto command = result.GetNamedString(L"command", L"");
                if (result.GetNamedBoolean(L"ok", false) && (command == L"quit" ||
                    (command == L"check-update" && result.GetNamedObject(L"data").GetNamedBoolean(L"update_started", false))))
                    dispatcher_.TryEnqueue([this] { exit_application(); });
            });
        if (glance::contracts::storage::portable && (std::ranges::any_of(command_line_arguments(), [](const auto& argument) { return argument == L"--maintenance"; }) ||
            glance::contracts::maintenance::failure(glance::contracts::storage::application_directory()) != ERROR_SUCCESS))
        {
            show_settings();
            get_self<implementation::SettingsWindow>(settings_window_)->ShowMaintenance();
        }
    }

    void App::show_duplicate_instance_notice()
    {
        try
        {
            duplicate_instance_window_ = Window();
            duplicate_instance_window_.Title(L"Glance");
            const auto root = Controls::Grid();
            root.RequestedTheme(glance::app::element_theme(
                glance::app::load_appearance_preferences().theme));
            root.Background(Application::Current().Resources()
                .Lookup(box_value(L"ApplicationPageBackgroundThemeBrush"))
                .as<Media::Brush>());
            const auto content = Controls::StackPanel();
            content.Margin(Thickness{ 24, 24, 24, 20 });
            content.Spacing(20);
            content.VerticalAlignment(VerticalAlignment::Center);

            const auto message = Controls::TextBlock();
            message.Text(glance::app::localize(L"DuplicateInstanceMessage"));
            message.FontSize(15);
            message.TextWrapping(TextWrapping::NoWrap);
            content.Children().Append(message);

            const auto confirm = Controls::Button();
            confirm.Content(box_value(glance::app::localize(L"OK")));
            confirm.HorizontalAlignment(HorizontalAlignment::Right);
            confirm.Click([this](IInspectable const&, RoutedEventArgs const&) {
                if (duplicate_instance_window_ != nullptr)
                {
                    duplicate_instance_window_.Close();
                }
            });
            content.Children().Append(confirm);
            root.Children().Append(content);
            duplicate_instance_window_.Content(root);

            HWND window{};
            check_hresult(duplicate_instance_window_.try_as<::IWindowNative>()->get_WindowHandle(&window));
            if (const HICON icon = LoadIconW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(IDI_GLANCE_APP)))
            {
                SendMessageW(window, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(icon));
                SendMessageW(window, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(icon));
            }
            if (const auto presenter = duplicate_instance_window_.AppWindow().Presenter()
                    .try_as<Microsoft::UI::Windowing::OverlappedPresenter>())
            {
                presenter.IsResizable(false);
                presenter.IsMinimizable(false);
                presenter.IsMaximizable(false);
            }

            constexpr int logical_width = 480;
            constexpr int logical_height = 160;
            const UINT dpi = GetDpiForWindow(window);
            const int width = MulDiv(logical_width, dpi, 96);
            const int height = MulDiv(logical_height, dpi, 96);
            MONITORINFO monitor_info{ sizeof(monitor_info) };
            GetMonitorInfoW(MonitorFromWindow(window, MONITOR_DEFAULTTOPRIMARY), &monitor_info);
            const int x = monitor_info.rcWork.left +
                ((monitor_info.rcWork.right - monitor_info.rcWork.left) - width) / 2;
            const int y = monitor_info.rcWork.top +
                ((monitor_info.rcWork.bottom - monitor_info.rcWork.top) - height) / 2;
            SetWindowPos(window, nullptr, x, y, width, height, SWP_NOACTIVATE | SWP_NOZORDER);

            duplicate_instance_window_.Closed([this](IInspectable const&, WindowEventArgs const&) {
                duplicate_instance_window_ = nullptr;
                Microsoft::UI::Xaml::Application::Current().Exit();
            });
            duplicate_instance_window_.Activate();
            confirm.IsTabStop(false);
            confirm.AllowFocusOnInteraction(false);
        }
        catch (const hresult_error& error)
        {
            glance::contracts::log_event(
                L"Duplicate instance notice failed: " + std::wstring(error.message()));
            if (duplicate_instance_window_ != nullptr)
            {
                duplicate_instance_window_.Close();
            }
            else
            {
                Microsoft::UI::Xaml::Application::Current().Exit();
            }
        }
    }

    void App::ensure_core_started()
    {
        if (core_launch_in_flight_ || core_access_repair_in_flight_ || shutting_down_.load()) return;
        refresh_core_process();
        if (core_process_ != nullptr && WaitForSingleObject(core_process_, 0) == WAIT_TIMEOUT)
        {
            return;
        }
        close_core_process();

        HANDLE mutex = OpenMutexW(SYNCHRONIZE, FALSE, L"Local\\Glance.Core");
        if (mutex != nullptr)
        {
            CloseHandle(mutex);
            return;
        }

        const auto now = GetTickCount64();
        if (last_core_launch_attempt_ms_ != 0 && now - last_core_launch_attempt_ms_ < 2000)
        {
            return;
        }
        last_core_launch_attempt_ms_ = now;

        const auto core_path = executable_directory() / L"Glance.Core.exe";
        if (!std::filesystem::exists(core_path))
        {
            glance::contracts::log_event(L"Glance.Core.exe was not found.");
            return;
        }

        core_launch_in_flight_ = true;
        launch_core_async();
    }

    fire_and_forget App::launch_core_async()
    {
        const auto lifetime = get_strong();
        const apartment_context ui;
        const bool portable = glance::contracts::access::installation_mode() == glance::contracts::access::InstallationMode::portable;
        const bool try_elevation = portable && !glance::app::current_process_is_elevated() &&
            !portable_elevation_attempted_ &&
            (portable_elevation_requested_ || glance::app::automatic_elevation_enabled());
        if (try_elevation) portable_elevation_attempted_ = true;
        portable_elevation_requested_ = false;
        const auto core_path = executable_directory() / L"Glance.Core.exe";
        bool elevated_started{};
        try
        {
            co_await resume_background();
            winrt::handle elevated_process;
            HRESULT elevation_result = E_FAIL;
            if (!shutting_down_.load() && try_elevation)
            {
                const auto parameters = L"--app-pid=" + std::to_wstring(GetCurrentProcessId());
                const auto directory = core_path.parent_path();
                SHELLEXECUTEINFOW execute{ sizeof(execute) };
                execute.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC | SEE_MASK_FLAG_NO_UI;
                execute.lpVerb = L"runas";
                execute.lpFile = core_path.c_str();
                execute.lpParameters = parameters.c_str();
                execute.lpDirectory = directory.c_str();
                execute.nShow = SW_HIDE;
                if (ShellExecuteExW(&execute))
                {
                    elevated_process.attach(execute.hProcess);
                    elevation_result = elevated_process ? S_OK : E_FAIL;
                }
                else elevation_result = HRESULT_FROM_WIN32(GetLastError());
            }
            co_await ui;
            if (try_elevation)
            {
                core_elevation_result_ = elevation_result;
                if (elevated_process && !shutting_down_.load())
                {
                    close_core_process();
                    core_process_id_ = GetProcessId(elevated_process.get());
                    core_process_ = elevated_process.detach();
                    elevated_started = true;
                }
            }
            if (elevated_started)
            {
                const auto deadline = GetTickCount64() + glance::contracts::process_watchdog_connect_grace_ms;
                while (!shutting_down_.load() && GetTickCount64() < deadline)
                {
                    refresh_core_process();
                    if (core_process_ && pipe_client_.connected() &&
                        core_process_id_ == pipe_client_.peer_process_id()) break;
                    co_await resume_after(std::chrono::milliseconds(100));
                    co_await ui;
                }
                refresh_core_process();
                const bool connected = core_process_ && pipe_client_.connected() &&
                    core_process_id_ == pipe_client_.peer_process_id();
                if (elevated_started && !connected)
                {
                    core_elevation_result_ = E_FAIL;
                    elevated_started = false;
                }
            }
            if (!shutting_down_.load() && !core_process_)
            {
                std::wstring command = L"\"" + core_path.wstring() + L"\" --app-pid=" + std::to_wstring(GetCurrentProcessId());
                STARTUPINFOW startup{ sizeof(startup) };
                PROCESS_INFORMATION process{};
                if (CreateProcessW(core_path.c_str(), command.data(), nullptr, nullptr, FALSE,
                    CREATE_NO_WINDOW, nullptr, core_path.parent_path().c_str(), &startup, &process))
                {
                    CloseHandle(process.hThread);
                    core_process_ = process.hProcess;
                    core_process_id_ = process.dwProcessId;
                    core_connection_grace_until_ms_ = GetTickCount64() + glance::contracts::process_watchdog_connect_grace_ms;
                }
            }
            glance::contracts::log_event(elevated_started ? L"Portable Core started through elevation." : L"Core started with inherited process permissions.");
        }
        catch (...) {}
        co_await ui;
        core_launch_in_flight_ = false;
    }

    bool App::HasAdministratorAccess() const noexcept
    {
        if (!pipe_client_.connected() || !core_process_ ||
            pipe_client_.peer_process_id() != core_process_id_ ||
            WaitForSingleObject(core_process_, 0) != WAIT_TIMEOUT) return false;
        if (privileged_access_ready_.load(std::memory_order_acquire)) return true;
        HANDLE raw_token{};
        if (!OpenProcessToken(core_process_, TOKEN_QUERY, &raw_token)) return false;
        winrt::handle token(raw_token);
        TOKEN_ELEVATION elevation{};
        DWORD size{};
        return GetTokenInformation(token.get(), TokenElevation, &elevation, sizeof(elevation), &size) &&
            elevation.TokenIsElevated != 0;
    }

    Windows::Foundation::IAsyncOperation<std::int32_t> App::RestartCoreAfterAccessRepair()
    {
        const auto lifetime = get_strong();
        const apartment_context ui;
        if (core_access_repair_in_flight_ || shutting_down_.load()) co_return E_FAIL;
        core_access_repair_in_flight_ = true;
        while (core_launch_in_flight_)
        {
            co_await resume_after(std::chrono::milliseconds(100));
            co_await ui;
        }
        refresh_core_process();
        static_cast<void>(pipe_client_.send(glance::contracts::MessageType::shutdown));
        const auto deadline = GetTickCount64() + 2000;
        while (core_process_ && WaitForSingleObject(core_process_, 0) == WAIT_TIMEOUT && GetTickCount64() < deadline)
        {
            co_await resume_after(std::chrono::milliseconds(50));
            co_await ui;
        }
        if (core_process_ && WaitForSingleObject(core_process_, 0) == WAIT_TIMEOUT)
        {
            static_cast<void>(pipe_client_.send(glance::contracts::MessageType::terminate_unresponsive));
            static_cast<void>(TerminateProcess(core_process_, ERROR_PROCESS_ABORTED));
            const auto force_deadline = GetTickCount64() + 2000;
            while (WaitForSingleObject(core_process_, 0) == WAIT_TIMEOUT && GetTickCount64() < force_deadline)
            {
                co_await resume_after(std::chrono::milliseconds(50));
                co_await ui;
            }
            if (WaitForSingleObject(core_process_, 0) != WAIT_OBJECT_0)
            {
                core_access_repair_in_flight_ = false;
                co_return E_FAIL;
            }
        }
        close_core_process();
        reset_core_health();
        portable_elevation_attempted_ = false;
        portable_elevation_requested_ = glance::contracts::access::installation_mode() != glance::contracts::access::InstallationMode::installed;
        core_elevation_result_ = E_FAIL;
        last_core_launch_attempt_ms_ = 0;
        core_access_repair_in_flight_ = false;
        ensure_core_started();
        while (core_launch_in_flight_)
        {
            co_await resume_after(std::chrono::milliseconds(100));
            co_await ui;
        }
        const auto access_deadline = GetTickCount64() + 7000;
        while (!HasAdministratorAccess() && GetTickCount64() < access_deadline && !shutting_down_.load())
        {
            co_await resume_after(std::chrono::milliseconds(100));
            co_await ui;
        }
        co_return HasAdministratorAccess() ? S_OK :
            (FAILED(core_elevation_result_) ? core_elevation_result_ : E_FAIL);
    }

    void App::start_core_watchdog()
    {
        if (core_watchdog_timer_ == nullptr)
        {
            core_watchdog_timer_ = DispatcherTimer();
            core_watchdog_timer_.Interval(std::chrono::milliseconds(
                glance::contracts::process_watchdog_interval_ms));
            core_watchdog_timer_.Tick([this](IInspectable const&, IInspectable const&) {
                if (shutting_down_.load(std::memory_order_acquire))
                {
                    return;
                }
                if (shutdown_event_ != nullptr &&
                    WaitForSingleObject(shutdown_event_, 0) == WAIT_OBJECT_0)
                {
                    exit_application();
                    return;
                }
                supervise_core();
            });
        }
        core_watchdog_timer_.Start();
    }

    void App::supervise_core()
    {
        if (core_launch_in_flight_ || core_access_repair_in_flight_) return;
        refresh_core_process();
        if (core_process_ == nullptr)
        {
            reset_core_health();
            ensure_core_started();
            return;
        }
        if (WaitForSingleObject(core_process_, 0) == WAIT_OBJECT_0)
        {
            glance::contracts::log_event(L"Core process exited unexpectedly; restarting it.");
            close_core_process();
            reset_core_health();
            ensure_core_started();
            return;
        }

        const auto now = GetTickCount64();
        if (!pipe_client_.connected())
        {
            pending_heartbeat_ = 0;
            if (now < core_connection_grace_until_ms_)
            {
                return;
            }
            if (++missed_heartbeats_ >= glance::contracts::process_watchdog_failure_limit)
            {
                terminate_unresponsive_core();
            }
            return;
        }

        if (pending_heartbeat_ != 0)
        {
            const auto acknowledged = last_heartbeat_ack_.load(std::memory_order_acquire);
            if (glance::contracts::heartbeat_acknowledged(pending_heartbeat_, acknowledged))
            {
                missed_heartbeats_ = 0;
            }
            else if (++missed_heartbeats_ >= glance::contracts::process_watchdog_failure_limit)
            {
                terminate_unresponsive_core();
                return;
            }
        }

        const auto sequence = ++heartbeat_sequence_;
        if (pipe_client_.send(glance::contracts::MessageType::heartbeat, {}, sequence))
        {
            pending_heartbeat_ = sequence;
        }
    }

    void App::refresh_core_process(DWORD process_id)
    {
        if (process_id == 0)
        {
            process_id = pipe_client_.connected() ? pipe_client_.peer_process_id() : 0;
        }
        if (process_id == 0 && core_process_ != nullptr &&
            WaitForSingleObject(core_process_, 0) == WAIT_TIMEOUT)
        {
            return;
        }
        if (process_id != 0 && process_id == core_process_id_ && core_process_ != nullptr)
        {
            return;
        }

        HANDLE process{};
        if (process_id != 0)
        {
            process = open_supervised_process(process_id);
        }
        if (process == nullptr)
        {
            process_id = 0;
            process = find_process_by_path(executable_directory() / L"Glance.Core.exe", process_id);
        }
        if (process == nullptr)
        {
            return;
        }

        close_core_process();
        core_process_ = process;
        core_process_id_ = process_id;
        core_connection_grace_until_ms_ =
            GetTickCount64() + glance::contracts::process_watchdog_connect_grace_ms;
    }

    void App::close_core_process() noexcept
    {
        privileged_access_ready_.store(false, std::memory_order_release);
        if (core_process_ != nullptr)
        {
            CloseHandle(core_process_);
            core_process_ = nullptr;
        }
        core_process_id_ = 0;
    }

    void App::reset_core_health() noexcept
    {
        pending_heartbeat_ = 0;
        missed_heartbeats_ = 0;
        last_heartbeat_ack_.store(0, std::memory_order_release);
    }

    void App::terminate_unresponsive_core()
    {
        glance::contracts::log_event(
            L"Core health check failed " +
            std::to_wstring(glance::contracts::process_watchdog_failure_limit) +
            L" consecutive times; terminating it for recovery.");
        static_cast<void>(pipe_client_.send(glance::contracts::MessageType::terminate_unresponsive));
        if (core_process_ != nullptr)
        {
            static_cast<void>(TerminateProcess(core_process_, ERROR_PROCESS_ABORTED));
        }
        reset_core_health();
        core_connection_grace_until_ms_ =
            GetTickCount64() + glance::contracts::process_watchdog_interval_ms;
    }

    void App::create_active_window()
    {
        active_window_state_.store(
            glance::contracts::PreviewWindowState::hidden,
            std::memory_order_release);
        active_window_ = make<MainWindow>();
        auto implementation = get_self<implementation::MainWindow>(active_window_);
        implementation->InitializeSession(
            next_instance_id_++,
            [this](std::uint64_t instance_id, glance::contracts::PreviewWindowState state) {
                handle_window_state(instance_id, state);
            },
            [this](std::string payload) {
                return pipe_client_.send(
                    glance::contracts::MessageType::gallery_request,
                    payload);
            });
    }

    void App::show_settings()
    {
        if (settings_window_ == nullptr)
        {
            settings_window_ = make<SettingsWindow>();
            get_self<implementation::SettingsWindow>(settings_window_)->InitializeSession(
                [this] { exit_application(); },
                [this] { apply_appearance_preferences(); },
                [this] { apply_text_preferences(); },
                [this] { apply_footer_preferences(); },
                [this] { apply_window_preferences(); },
                [this](std::wstring component_id) {
                    if (active_window_ != nullptr)
                    {
                        get_self<implementation::MainWindow>(active_window_)
                            ->ApplyComponentSettings(component_id);
                    }
                    for (const auto& window : detached_windows_)
                    {
                        get_self<implementation::MainWindow>(window)
                            ->ApplyComponentSettings(component_id);
                    }
                },
                [this](std::string language_tag) {
                    return pipe_client_.send(
                        glance::contracts::MessageType::source_status_request,
                        language_tag);
                },
                [this] {
                    return core_network_client_.check_for_updates(GLANCE_VERSION_WSTRING);
                },
                [this](
                    const glance::contracts::NetworkDownloadRequest& request,
                    const std::atomic_bool& cancelled,
                    const glance::app::CoreNetworkClient::DownloadProgressCallback& progress) {
                    return core_network_client_.download(request, cancelled, progress);
                },
                [this] {
                    pending_update_.reset();
                    automatic_update_check_in_flight_ = false;
                    core_network_client_.forget_automatic_update_requests();
                });
            settings_window_.Closed([this](IInspectable const&, WindowEventArgs const&) {
                auto closed_window = std::exchange(settings_window_, nullptr);
                dispatcher_.TryEnqueue([closed_window] {});
            });
        }
        get_self<implementation::SettingsWindow>(settings_window_)->ShowAndActivate();
    }

    void App::apply_appearance_preferences()
    {
        glance::app::apply_accent_resources(glance::app::load_appearance_preferences());
        if (active_window_ != nullptr)
        {
            const auto window = get_self<implementation::MainWindow>(active_window_);
            window->ApplyAppearancePreferences();
            window->ApplyLocalizedResources();
        }
        for (const auto& window : detached_windows_)
        {
            const auto implementation = get_self<implementation::MainWindow>(window);
            implementation->ApplyAppearancePreferences();
            implementation->ApplyLocalizedResources();
        }
        if (settings_window_ != nullptr)
        {
            const auto window = get_self<implementation::SettingsWindow>(settings_window_);
            window->ApplyAppearancePreferences();
            window->ApplyLocalizedResources();
        }
    }

    void App::apply_text_preferences()
    {
        if (active_window_ != nullptr)
        {
            get_self<implementation::MainWindow>(active_window_)->ApplyTextPreferences();
        }
        for (const auto& window : detached_windows_)
        {
            get_self<implementation::MainWindow>(window)->ApplyTextPreferences();
        }
    }

    void App::apply_footer_preferences()
    {
        if (active_window_ != nullptr)
        {
            get_self<implementation::MainWindow>(active_window_)->ApplyFooterPreferences();
        }
        for (const auto& window : detached_windows_)
        {
            get_self<implementation::MainWindow>(window)->ApplyFooterPreferences();
        }
    }

    void App::apply_window_preferences()
    {
        if (active_window_ != nullptr)
        {
            get_self<implementation::MainWindow>(active_window_)->ApplyWindowPreferences();
        }
        for (const auto& window : detached_windows_)
        {
            get_self<implementation::MainWindow>(window)->ApplyWindowPreferences();
        }
    }

    void App::request_automatic_update_check()
    {
        if (automatic_update_check_in_flight_ || pending_update_)
        {
            return;
        }
        const auto preferences = glance::app::load_update_preferences();
        if (!glance::app::automatic_update_check_due(preferences, unix_time_now()))
        {
            return;
        }
        automatic_update_check_in_flight_ =
            core_network_client_.request_automatic_update_check(
                GLANCE_VERSION_WSTRING,
                preferences.last_successful_check);
    }

    void App::handle_automatic_update_result(
        std::optional<glance::contracts::UpdateCheckResult> result)
    {
        if (dispatcher_ == nullptr)
        {
            return;
        }
        static_cast<void>(dispatcher_.TryEnqueue(
            [this, result = std::move(result)]() mutable {
                automatic_update_check_in_flight_ = false;
                if (!result)
                {
                    return;
                }
                auto preferences = glance::app::load_update_preferences();
                if (!preferences.automatic_check_enabled)
                {
                    pending_update_.reset();
                    return;
                }

                const auto now = unix_time_now();
                if (glance::contracts::update_check_succeeded(result->status))
                {
                    preferences.last_successful_check = result->checked_at != 0
                        ? result->checked_at
                        : now;
                    preferences.retry_after = 0;
                    glance::app::save_update_preferences(preferences);
                    if (result->status == glance::contracts::UpdateCheckStatus::update_available)
                    {
                        if (glance::app::update_version_is_skipped(
                                preferences,
                                result->latest_version))
                        {
                            pending_update_.reset();
                            return;
                        }
                        pending_update_ = std::move(*result);
                    }
                    return;
                }

                preferences.retry_after = now + 60ULL * 60ULL;
                glance::app::save_update_preferences(preferences);
            }));
    }

    void App::show_pending_update_prompt()
    {
        if (!pending_update_ || update_prompt_active_ || active_window_ == nullptr)
        {
            return;
        }
        if (!glance::app::load_update_preferences().automatic_check_enabled)
        {
            pending_update_.reset();
            return;
        }

        auto update = std::move(*pending_update_);
        pending_update_.reset();
        update_prompt_active_ = true;
        show_update_prompt(std::move(update));
    }

    fire_and_forget App::show_update_prompt(
        glance::contracts::UpdateCheckResult update)
    {
        const auto host = active_window_;
        const auto close_host = [&] {
            update_prompt_active_ = false;
            if (host != nullptr)
            {
                const auto preview_window =
                    get_self<implementation::MainWindow>(host);
                preview_window->HidePreview();
                preview_window->SetXamlModalOverlayActive(false);
            }
        };

        try
        {
            if (host == nullptr)
            {
                close_host();
                co_return;
            }

            get_self<implementation::MainWindow>(host)
                ->SetXamlModalOverlayActive(true);
            const auto result = co_await implementation::SettingsWindow::ShowUpdateResultDialog(
                get_self<implementation::MainWindow>(host)->RootGrid().XamlRoot(),
                update,
                true);
            close_host();

            if (result == static_cast<std::int32_t>(
                    implementation::SettingsWindow::UpdatePromptResult::failed))
            {
                pending_update_ = std::move(update);
                glance::contracts::log_event(L"Update prompt could not be shown.");
            }
            else if (result == static_cast<std::int32_t>(
                    implementation::SettingsWindow::UpdatePromptResult::download))
            {
                show_settings();
                if (settings_window_ != nullptr)
                {
                    get_self<implementation::SettingsWindow>(settings_window_)
                        ->ShowUpdateDownload(std::move(update.installer));
                }
            }
            else if (result == static_cast<std::int32_t>(
                         implementation::SettingsWindow::UpdatePromptResult::skip))
            {
                auto preferences = glance::app::load_update_preferences();
                preferences.skipped_version = std::move(update.latest_version);
                glance::app::save_update_preferences(preferences);
            }
        }
        catch (const hresult_error& error)
        {
            glance::contracts::log_event(
                L"Update prompt failed: " + std::wstring(error.message()));
            close_host();
        }
        catch (...)
        {
            glance::contracts::log_event(L"Update prompt failed.");
            close_host();
        }
    }

    void App::exit_application()
    {
        if (shutting_down_.exchange(true, std::memory_order_acq_rel))
        {
            return;
        }
        if (core_watchdog_timer_ != nullptr)
        {
            core_watchdog_timer_.Stop();
        }
        if (shutdown_event_ != nullptr)
        {
            SetEvent(shutdown_event_);
        }
        const bool shutdown_sent = pipe_client_.send(glance::contracts::MessageType::shutdown);
        glance::contracts::log_event(
            shutdown_sent ? L"Core shutdown requested." : L"Core shutdown request could not be sent.");
        tray_icon_.reset();
        pipe_client_.stop();
        if (settings_window_ != nullptr)
        {
            settings_window_.Close();
            settings_window_ = nullptr;
        }
        for (const auto& window : detached_windows_)
        {
            get_self<implementation::MainWindow>(window)->CloseForReplacement();
        }
        detached_windows_.clear();
        if (active_window_ != nullptr)
        {
            get_self<implementation::MainWindow>(active_window_)->CloseForReplacement();
            active_window_ = nullptr;
        }
        glance::contracts::log_event(L"Preview windows released for shutdown.");
        glance::app::shutdown_components();
        glance::contracts::log_event(L"Component shutdown complete.");
        Microsoft::UI::Xaml::Application::Current().Exit();
    }

    void App::handle_pipe_message(
        glance::contracts::MessageType type,
        std::uint32_t flags,
        std::string payload)
    {
        if (type == glance::contracts::MessageType::privileged_access_state)
        {
            privileged_access_ready_.store(flags == 1, std::memory_order_release);
            dispatcher_.TryEnqueue([this] {
                if (!shutting_down_.load(std::memory_order_acquire) && settings_window_ != nullptr)
                    get_self<implementation::SettingsWindow>(settings_window_)->refresh_runtime_statuses();
            });
            return;
        }
        if (type == glance::contracts::MessageType::terminate_unresponsive)
        {
            glance::contracts::log_event(L"Core requested emergency UI termination.");
            TerminateProcess(GetCurrentProcess(), ERROR_PROCESS_ABORTED);
            return;
        }
        if (type == glance::contracts::MessageType::heartbeat_ack)
        {
            auto acknowledged = last_heartbeat_ack_.load(std::memory_order_relaxed);
            while (flags > acknowledged &&
                   !last_heartbeat_ack_.compare_exchange_weak(
                       acknowledged,
                       flags,
                       std::memory_order_release,
                       std::memory_order_relaxed))
            {
            }
            return;
        }
        if (shutting_down_.load(std::memory_order_acquire))
        {
            return;
        }
        if (core_network_client_.handle_message(type, payload))
        {
            return;
        }
        dispatcher_.TryEnqueue([this, type, flags, payload = std::move(payload)]() mutable {
            if (shutting_down_.load(std::memory_order_acquire))
            {
                return;
            }
            if (type == glance::contracts::MessageType::heartbeat)
            {
                static_cast<void>(pipe_client_.send(
                    glance::contracts::MessageType::heartbeat_ack,
                    {},
                    flags));
            }
            else if (type == glance::contracts::MessageType::hello_ack)
            {
                static_cast<void>(pipe_client_.send(
                    glance::contracts::MessageType::preview_state_changed,
                    {},
                    static_cast<std::uint32_t>(active_window_state_.load(std::memory_order_acquire))));
            }
            else if (type == glance::contracts::MessageType::open_active_preview)
            {
                open_preview(payload);
            }
            else if (type == glance::contracts::MessageType::close_active_preview)
            {
                close_active_preview(flags == glance::contracts::close_preview_escape_flag);
            }
            else if (type == glance::contracts::MessageType::gallery_response)
            {
                try
                {
                    const auto root = winrt::Windows::Data::Json::JsonObject::Parse(to_hstring(payload));
                    const auto window_id = parse_u64(root.GetNamedString(L"windowId"));
                    if (!window_id)
                    {
                        return;
                    }
                    if (active_window_ != nullptr)
                    {
                        const auto window = get_self<implementation::MainWindow>(active_window_);
                        if (window->InstanceId() == *window_id)
                        {
                            window->HandleGalleryResponse(payload);
                            return;
                        }
                    }
                    for (const auto& detached_window : detached_windows_)
                    {
                        const auto window = get_self<implementation::MainWindow>(detached_window);
                        if (window->InstanceId() == *window_id)
                        {
                            window->HandleGalleryResponse(payload);
                            return;
                        }
                    }
                }
                catch (...)
                {
                }
            }
            else if (type == glance::contracts::MessageType::source_status_response &&
                     settings_window_ != nullptr)
            {
                get_self<implementation::SettingsWindow>(settings_window_)
                    ->HandleSourceStatuses(payload);
            }
        });
    }

    void App::handle_connection_changed(bool connected)
    {
        if (!connected) privileged_access_ready_.store(false, std::memory_order_release);
        if (!connected)
        {
            core_network_client_.disconnect();
        }
        if (shutting_down_.load(std::memory_order_acquire))
        {
            return;
        }
        glance::contracts::log_event(connected ? L"Core pipe connected." : L"Core pipe disconnected.");
        dispatcher_.TryEnqueue([this, connected] {
            if (shutting_down_.load(std::memory_order_acquire))
            {
                return;
            }
            if (connected)
            {
                refresh_core_process(pipe_client_.peer_process_id());
                reset_core_health();
                core_connection_grace_until_ms_ = 0;
                if (settings_window_ != nullptr)
                    get_self<implementation::SettingsWindow>(settings_window_)->refresh_runtime_statuses();
                return;
            }
            automatic_update_check_in_flight_ = false;
            if (active_window_ != nullptr)
            {
                get_self<implementation::MainWindow>(active_window_)->HandleGalleryDisconnect();
            }
            for (const auto& window : detached_windows_)
            {
                get_self<implementation::MainWindow>(window)->HandleGalleryDisconnect();
            }
            reset_core_health();
            core_connection_grace_until_ms_ = GetTickCount64();
            if (settings_window_ != nullptr)
                get_self<implementation::SettingsWindow>(settings_window_)->refresh_runtime_statuses();
        });
    }

    void App::handle_window_state(
        std::uint64_t instance_id,
        glance::contracts::PreviewWindowState state)
    {
        if (shutting_down_.load(std::memory_order_acquire))
        {
            return;
        }
        const bool is_active_window = active_window_ != nullptr
            && get_self<implementation::MainWindow>(active_window_)->InstanceId() == instance_id;
        if (is_active_window)
        {
            active_window_state_.store(state, std::memory_order_release);
            static_cast<void>(pipe_client_.send(
                glance::contracts::MessageType::preview_state_changed,
                {},
                static_cast<std::uint32_t>(state)));
        }

        if (state == glance::contracts::PreviewWindowState::detached_pinned_topmost && is_active_window)
        {
            detached_windows_.push_back(active_window_);
            active_window_ = nullptr;
            create_active_window();
        }
        else if (state == glance::contracts::PreviewWindowState::closed)
        {
            // Closing a WinUI window synchronously raises WM_NCDESTROY. Keep its
            // final reference until the close callback and timer tick have unwound.
            static_cast<void>(dispatcher_.TryEnqueue([this, instance_id] {
                if (shutting_down_.load(std::memory_order_acquire))
                {
                    return;
                }
                const bool active = active_window_ != nullptr
                    && get_self<implementation::MainWindow>(active_window_)->InstanceId() == instance_id;
                if (active)
                {
                    active_window_ = nullptr;
                    create_active_window();
                    return;
                }
                std::erase_if(detached_windows_, [instance_id](const auto& window) {
                    return get_self<implementation::MainWindow>(window)->InstanceId() == instance_id;
                });
            }));
        }
    }

    void App::open_preview(std::string_view payload)
    {
        std::vector<glance::app::PreviewFile> files;
        std::uint32_t focused_index{};
        std::uint32_t source_kind{};
        std::uintptr_t source_window{};
        std::wstring source_id;
        std::uint64_t source_capabilities{};

        try
        {
            const auto root = winrt::Windows::Data::Json::JsonObject::Parse(to_hstring(payload));
            const auto json_files = root.GetNamedArray(L"files");
            files.reserve(json_files.Size());
            for (std::uint32_t index = 0; index < json_files.Size(); ++index)
            {
                const auto object = json_files.GetObjectAt(index);
                glance::app::PreviewFile file;
                file.display_name = object.GetNamedString(L"displayName").c_str();
                file.path = object.GetNamedString(L"path").c_str();
                file.parsing_name = object.GetNamedString(L"parsingName").c_str();
                const auto shell_id_list = decode_hex(
                    object.GetNamedString(L"shellIdList", L"").c_str());
                const auto size = parse_u64(object.GetNamedString(L"size"));
                const auto creation_time = parse_u64(object.GetNamedString(L"creationTime"));
                const auto last_write_time = parse_u64(object.GetNamedString(L"lastWriteTime"));
                if (!shell_id_list || !size || !creation_time || !last_write_time)
                {
                    return;
                }
                file.shell_id_list = std::move(*shell_id_list);
                file.size = *size;
                file.creation_time = *creation_time;
                file.last_write_time = *last_write_time;
                file.attributes = static_cast<std::uint32_t>(object.GetNamedNumber(L"attributes"));
                file.is_filesystem = object.GetNamedBoolean(L"isFilesystem");
                file.is_cloud_placeholder = object.GetNamedBoolean(L"isCloudPlaceholder");
                files.push_back(std::move(file));
            }
            focused_index = static_cast<std::uint32_t>(root.GetNamedNumber(L"focusedIndex"));
            source_kind = static_cast<std::uint32_t>(root.GetNamedNumber(L"sourceKind"));
            const auto source_window_value = parse_u64(root.GetNamedString(L"sourceWindow"));
            if (!source_window_value)
            {
                return;
            }
            source_window = static_cast<std::uintptr_t>(*source_window_value);
            source_id = root.GetNamedString(L"sourceId", L"").c_str();
            source_capabilities = parse_u64(
                root.GetNamedString(L"sourceCapabilities", L"0")).value_or(0);
        }
        catch (const hresult_error&)
        {
            return;
        }
        catch (const std::exception&)
        {
            return;
        }

        if (!files.empty())
        {
            const auto selected_index = std::min<std::uint32_t>(
                focused_index,
                static_cast<std::uint32_t>(files.size() - 1));
            const auto selected_path = files[selected_index].path;
            std::vector<Glance::App::MainWindow> conflicting_windows;
            if (!selected_path.empty())
            {
                for (const auto& window : detached_windows_)
                {
                    if (get_self<implementation::MainWindow>(window)->IsPreviewingFile(selected_path))
                    {
                        conflicting_windows.push_back(window);
                    }
                }
            }
            for (const auto& window : conflicting_windows)
            {
                glance::contracts::log_event(
                    L"Closing a pinned preview before reopening the same file.");
                get_self<implementation::MainWindow>(window)->CloseForReplacement();
            }
        }

        if (active_window_ == nullptr)
        {
            glance::contracts::log_event(L"No active preview window; creating a replacement.");
            create_active_window();
        }
        glance::contracts::log_event(L"Dispatching the preview request to the active window.");
        get_self<implementation::MainWindow>(active_window_)->ShowPreview(
            std::move(files),
            focused_index,
            source_kind,
            reinterpret_cast<HWND>(source_window),
            std::move(source_id),
            source_capabilities);
        request_automatic_update_check();
        glance::contracts::log_event(L"Preview request dispatch complete.");
    }

    void App::close_active_preview(bool dismiss_overlay)
    {
        if (active_window_ != nullptr && !update_prompt_active_)
        {
            if (dismiss_overlay && get_self<implementation::MainWindow>(active_window_)->TryCloseSearch()) return;
            get_self<implementation::MainWindow>(active_window_)->HidePreview();
        }
    }
}
