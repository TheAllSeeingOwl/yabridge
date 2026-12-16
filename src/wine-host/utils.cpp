// yabridge: a Wine plugin bridge
// Copyright (C) 2020-2026 Robbert van der Helm
//
// This program is free software: you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation, either version 3 of the License, or
// (at your option) any later version.
//
// This program is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
// GNU General Public License for more details.
//
// You should have received a copy of the GNU General Public License
// along with this program.  If not, see <https://www.gnu.org/licenses/>.

#include "utils.h"

#include <dirent.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#include <algorithm>
#include <array>
#include <cstddef>
#include <iostream>
#include <string_view>
#include <unordered_map>
#include <stdexcept>

#include "bridges/common.h"

using namespace std::literals::chrono_literals;

uint32_t WINAPI
win32_thread_trampoline(fu2::unique_function<void()>* entry_point) {
    (*entry_point)();
    delete entry_point;

    return 0;
}

Win32Thread::Win32Thread() noexcept : handle_(nullptr, nullptr) {}

Win32Thread::~Win32Thread() noexcept {
    if (handle_) {
        WaitForSingleObject(handle_.get(), INFINITE);
    }
}

Win32Thread::Win32Thread(Win32Thread&& o) noexcept
    : handle_(std::move(o.handle_)) {
    o.handle_.reset();
}

Win32Thread& Win32Thread::operator=(Win32Thread&& o) noexcept {
    // Like `std::jthread`, which this mimics, and like the destructor, the
    // thread this object held so far is waited for first instead of being
    // left running without an owner
    if (handle_ && handle_ != o.handle_) {
        WaitForSingleObject(handle_.get(), INFINITE);
    }
    handle_ = std::move(o.handle_);
    o.handle_.reset();

    return *this;
}

Win32Timer::Win32Timer() noexcept {}

Win32Timer::Win32Timer(HWND window_handle,
                       size_t timer_id,
                       unsigned int interval_ms) noexcept
    : window_handle_(window_handle), timer_id_(timer_id) {
    SetTimer(window_handle, timer_id, interval_ms, nullptr);
}

Win32Timer::~Win32Timer() noexcept {
    if (timer_id_) {
        KillTimer(window_handle_, *timer_id_);
    }
}

Win32Timer::Win32Timer(Win32Timer&& o) noexcept
    : window_handle_(o.window_handle_), timer_id_(std::move(o.timer_id_)) {
    o.timer_id_.reset();
}

Win32Timer& Win32Timer::operator=(Win32Timer&& o) noexcept {
    window_handle_ = o.window_handle_;
    timer_id_ = std::move(o.timer_id_);
    o.timer_id_.reset();

    return *this;
}

static LRESULT CALLBACK main_context_window_proc(HWND window,
                                                 UINT message,
                                                 WPARAM wParam,
                                                 LPARAM lParam) {
    if (message == WM_APP) {
        std::unique_ptr<fu2::unique_function<void()>> task(
            reinterpret_cast<fu2::unique_function<void()>*>(lParam));
        (*task)();
        return 0;
    }
    return DefWindowProc(window, message, wParam, lParam);
}

MainContext::MainContext()
    : context_(),
      events_timer_(context_),
      watchdog_context_(),
      watchdog_timer_(watchdog_context_) {
    static const ATOM window_class = [] {
        WNDCLASS cls{};
        cls.lpfnWndProc = main_context_window_proc;
        cls.hInstance = GetModuleHandle(nullptr);
        cls.lpszClassName = "yabridge main context";
        return RegisterClass(&cls);
    }();
    if (!window_class ||
        !(task_window_ = CreateWindowEx(0, MAKEINTATOM(window_class), "", 0, 0,
                                        0, 0, 0, HWND_MESSAGE, nullptr,
                                        GetModuleHandle(nullptr), nullptr))) {
        throw std::runtime_error("Could not create the GUI task window");
    }
}

MainContext::~MainContext() {
    // The thread is waited for when its handle is destroyed, which has to
    // happen before the descriptor it waits on is closed
    if (x11_input_wakeup_stop_fd_ >= 0) {
        const uint64_t value = 1;
        [[maybe_unused]] const ssize_t written =
            write(x11_input_wakeup_stop_fd_, &value, sizeof(value));
        { Win32Thread thread = std::move(x11_input_wakeup_thread_); }
        close(x11_input_wakeup_stop_fd_);
    }

    MSG message;
    while (PeekMessage(&message, task_window_, WM_APP, WM_APP, PM_REMOVE)) {
        delete reinterpret_cast<fu2::unique_function<void()>*>(message.lParam);
    }
    DestroyWindow(task_window_);
}

void MainContext::post_gui_task(fu2::unique_function<void()> task) {
    auto pending =
        std::make_unique<fu2::unique_function<void()>>(std::move(task));
    if (!PostMessage(task_window_, WM_APP, 0,
                     reinterpret_cast<LPARAM>(pending.get()))) {
        throw std::runtime_error("Could not post a GUI task");
    }
    pending.release();
    try {
        asio::post(context_, [this]() {
            MSG message;
            while (PeekMessage(&message, task_window_, WM_APP, WM_APP,
                               PM_REMOVE)) {
                DispatchMessage(&message);
            }
        });
    } catch (const std::bad_alloc&) {
    }
}

#ifdef WITH_ARA
static thread_local MainContext* ara_timer_context = nullptr;

static void CALLBACK poll_ara_timer(HWND, UINT, UINT_PTR, DWORD) {
    if (ara_timer_context)
        ara_timer_context->poll_ara_context();
}
#endif

void MainContext::run() {
#ifdef WITH_ARA
    // Modal Win32 dialogs must still service ARA model calls.
    ara_timer_context = this;
    const UINT_PTR ara_timer = SetTimer(nullptr, 0, 20, poll_ara_timer);
    if (!ara_timer)
        throw std::runtime_error("Could not start the ARA GUI timer");
#endif
    // We need to know which thread is the GUI thread because mutual recursion
    // in VST3 plugins needs to be handled differently depending on whether the
    // potentially mutually recursive function was called from an audio thread
    // or a GUI thread
    gui_thread_id_ = GetCurrentThreadId();

    // NOTE: We allow disabling the watchdog timer to allow the Wine process to
    //       be run from a separate namespace. This is not something you'd
    //       normally want to enable.
    if (is_watchdog_timer_disabled()) {
        std::cerr << "WARNING: Watchdog timer disabled. Not protecting"
                  << std::endl;
        std::cerr << "         against dangling processes." << std::endl;
    } else {
        // To account for hosts terminating before the bridged plugin has
        // initialized, we'll do the first watchdog check five seconds. After
        // this we'll run the timer on a 30 second interval.
        async_handle_watchdog_timer(5s);

        watchdog_handler_ = Win32Thread([&]() {
            pthread_setname_np(pthread_self(), "watchdog");

            watchdog_context_.run();
        });
    }

    context_.run();
#ifdef WITH_ARA
    KillTimer(nullptr, ara_timer);
    ara_timer_context = nullptr;
#endif

    // We only need to check if the host is still running while the main context
    // is also running. If a stop was requested, the entire application is
    // supposed to shut down. Otherwise `watchdog_handler` would just block on
    // the join as the watchdog timer is still active.
    watchdog_context_.stop();
}


/**
 * Whether a file descriptor is a connection to an X11 server. Abstract socket
 * names start with a null byte, so this searches the whole address.
 */
static bool is_x11_connection(int fd) noexcept {
    sockaddr_un address{};
    socklen_t length = sizeof(address);
    if (getpeername(fd, reinterpret_cast<sockaddr*>(&address), &length) != 0 ||
        address.sun_family != AF_UNIX ||
        length <= offsetof(sockaddr_un, sun_path)) {
        return false;
    }

    const std::string_view path(
        address.sun_path,
        std::min(static_cast<size_t>(length) - offsetof(sockaddr_un, sun_path),
                 sizeof(address.sun_path)));
    return path.find(".X11-unix/X") != std::string_view::npos;
}

void MainContext::start_x11_input_wakeup(
    fu2::unique_function<void()> callback) {
    x11_input_wakeup_started_ = true;

    x11_input_wakeup_stop_fd_ = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (x11_input_wakeup_stop_fd_ < 0) {
        return;
    }

    x11_input_callback_ = std::move(callback);
    x11_input_wakeup_thread_ = Win32Thread([this]() { run_x11_input_wakeup(); });
}

void MainContext::run_x11_input_wakeup() noexcept {
    pthread_setname_np(pthread_self(), "x11-wakeup");

    const int epoll_fd = epoll_create1(EPOLL_CLOEXEC);
    if (epoll_fd < 0) {
        return;
    }

    epoll_event stop_event{};
    stop_event.events = EPOLLIN;
    stop_event.data.fd = x11_input_wakeup_stop_fd_;
    epoll_ctl(epoll_fd, EPOLL_CTL_ADD, x11_input_wakeup_stop_fd_, &stop_event);

    // The descriptors being watched, with the inode of their socket so a
    // descriptor number that Wine closed and reused is noticed
    std::unordered_map<int, ino_t> watched;
    const auto rescan = [&]() {
        for (auto it = watched.begin(); it != watched.end();) {
            struct stat info {};
            if (fstat(it->first, &info) != 0 || info.st_ino != it->second) {
                // A closed descriptor already left the epoll set, so this may
                // fail, which is fine
                epoll_ctl(epoll_fd, EPOLL_CTL_DEL, it->first, nullptr);
                it = watched.erase(it);
            } else {
                ++it;
            }
        }

        DIR* fds = opendir("/proc/self/fd");
        if (!fds) {
            return;
        }
        while (const dirent* entry = readdir(fds)) {
            const int fd = atoi(entry->d_name);
            if (entry->d_name[0] == '.' || fd == epoll_fd ||
                fd == x11_input_wakeup_stop_fd_ || fd == dirfd(fds) ||
                watched.contains(fd)) {
                continue;
            }

            struct stat info {};
            if (fstat(fd, &info) != 0 || !S_ISSOCK(info.st_mode) ||
                !is_x11_connection(fd)) {
                continue;
            }

            epoll_event event{};
            event.events = EPOLLIN | EPOLLET;
            event.data.fd = fd;
            if (epoll_ctl(epoll_fd, EPOLL_CTL_ADD, fd, &event) == 0) {
                watched.emplace(fd, info.st_ino);
            }
        }
        closedir(fds);
    };

    rescan();
    auto last_rescan = std::chrono::steady_clock::now();
    std::array<epoll_event, 16> events{};
    while (true) {
        const int num_events = epoll_wait(epoll_fd, events.data(),
                                          static_cast<int>(events.size()), 1000);
        bool stop = false;
        bool input = false;
        for (int i = 0; i < num_events; i++) {
            if (events[i].data.fd == x11_input_wakeup_stop_fd_) {
                stop = true;
            } else {
                input = true;
            }
        }
        if (stop) {
            break;
        }

        if (input && !x11_input_wakeup_pending_.exchange(true)) {
            try {
                asio::post(context_, [this]() {
                    x11_input_wakeup_pending_ = false;
                    x11_input_callback_();
                });
            } catch (const std::exception&) {
                x11_input_wakeup_pending_ = false;
            }
        }

        if (std::chrono::steady_clock::now() - last_rescan >= 1s) {
            rescan();
            last_rescan = std::chrono::steady_clock::now();
        }
    }

    close(epoll_fd);
}
void MainContext::stop() noexcept {
    if (x11_input_wakeup_stop_fd_ >= 0) {
        const uint64_t value = 1;
        [[maybe_unused]] const ssize_t written =
            write(x11_input_wakeup_stop_fd_, &value, sizeof(value));
    }

    context_.stop();
}

void MainContext::update_timer_interval(
    std::chrono::steady_clock::duration new_interval) noexcept {
    timer_interval_ = new_interval;
}

MainContext::WatchdogGuard::WatchdogGuard(
    HostBridge& bridge,
    std::unordered_set<HostBridge*>& watched_bridges,
    std::mutex& watched_bridges_mutex)
    : bridge_(&bridge),
      watched_bridges_(watched_bridges),
      watched_bridges_mutex_(watched_bridges_mutex) {
    std::lock_guard lock(watched_bridges_mutex);
    watched_bridges.insert(&bridge);
}

MainContext::WatchdogGuard::~WatchdogGuard() noexcept {
    if (is_active_) {
        std::lock_guard lock(watched_bridges_mutex_.get());
        watched_bridges_.get().erase(bridge_);
    }
}

MainContext::WatchdogGuard::WatchdogGuard(WatchdogGuard&& o) noexcept
    : bridge_(std::move(o.bridge_)),
      watched_bridges_(std::move(o.watched_bridges_)),
      watched_bridges_mutex_(std::move(o.watched_bridges_mutex_)) {
    o.is_active_ = false;
}

MainContext::WatchdogGuard& MainContext::WatchdogGuard::operator=(
    WatchdogGuard&& o) noexcept {
    bridge_ = std::move(o.bridge_);
    watched_bridges_ = std::move(o.watched_bridges_);
    watched_bridges_mutex_ = std::move(o.watched_bridges_mutex_);
    o.is_active_ = false;

    return *this;
}

MainContext::WatchdogGuard MainContext::register_watchdog(HostBridge& bridge) {
    // The guard's constructor and destructor will handle actually registering
    // and unregistering the bridge from `watched_bridges`
    return WatchdogGuard(bridge, watched_bridges_, watched_bridges_mutex_);
}

void MainContext::async_handle_watchdog_timer(
    std::chrono::steady_clock::duration interval) {
    watchdog_timer_.expires_at(std::chrono::steady_clock::now() + interval);
    watchdog_timer_.async_wait([&](const std::error_code& error) {
        if (error) {
            return;
        }

        // When the `WatchdogGuard` field on `HostBridge` gets destroyed, that
        // bridge instance will be removed from `watched_bridges`. So if our
        // call to `HostBridge::shutdown_if_dangling()` shuts the plugin down,
        // the instance will be removed after this lambda exits.
        std::lock_guard lock(watched_bridges_mutex_);
        for (auto& bridge : watched_bridges_) {
            bridge->shutdown_if_dangling();
        }

        async_handle_watchdog_timer(30s);
    });
}
