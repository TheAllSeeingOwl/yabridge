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

#pragma once

#include <algorithm>
#include <condition_variable>
#include <exception>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <type_traits>
#include <vector>

#ifdef __WINE__
#include "../wine-host/use-linux-asio.h"
#endif
#include <asio/dispatch.hpp>
#include <asio/io_context.hpp>
#include <asio/post.hpp>

#include "utils.h"

/**
 * A helper to allow mutually recursive calling sequences with remote function
 * calls. Some plugins (and hosts) are very picky about which thread a function
 * call is coming from. This becomes an issue when the other side calls another
 * function in response to a function call, and when that other function _has_
 * to be handled on the same thread that called the first function. An example
 * of this is a VST3 plugin requesting a resize from the host. In response to
 * this the host will ask the plugin again for its current size, after which the
 * host will inform the plugin about its current size, and only then will the
 * original function call return. The issue here is that all of those function
 * calls have to be handled from both the plugin's and the host's GUI thread.
 * This helper lets you perform (potentially) mutually recursive function calls
 * where we'll spawn a new thread to do the blocking socket operations, and it
 * also lets you handle (potentially) mutually recursive function calls by
 * executing those on the original calling thread that initiated the mutually
 * recursive call sequence. For illustration, this looks like this:
 *
 * ```
 * thread 1: fork(fn)-\------------------/--foo()--\-----------/-
 * thread ?:           \   handle(foo)--/           \--...    /
 * thread 2:            \-----waiting for fn() to return-----/
 * ```
 *
 * Here `fork(fn)` will call the function `fn` on a new thread (which presumably
 * does some blocking socket operations), and `handle(foo)` will call `foo()` on
 * the thread that originally called `fork(fn)`. If the function passed to
 * `handle()` also calls `fork()` (or more likely, the function pass to
 * `handle()` calls an unmanaged plugin/host function that ends up performing a
 * mutually recursive callback), then this sequence allows for arbitrarily
 * nested mutual recursion.
 *
 * @tparam Thread The thread implementation to use. On the Linux side this
 *   should be `std::jthread` and on the Wine side this should be `Win32Thread`.
 */
template <typename Thread>
class MutualRecursionHelper {
   public:
    /**
     * Run `fn` from another thread, during calls to `handle()` and
     * `maybe_handle()` on this thread. See the docstring on
     * `MutualRecursionHelper` for more information on this mechanism.
     *
     * @param fn A (blocking) function that should be called on another thread..
     *   This function will normally send a message to the other side using
     *   sockets, and it will then idly wait for a response.
     *
     * @return The return value of `fn`.
     */
    template <std::invocable F>
    std::invoke_result_t<F> fork(F&& fn) {
        return fork(
            std::forward<F>(fn),
            [](const std::shared_ptr<asio::io_context>&) {},
            [](const std::shared_ptr<asio::io_context>&) {});
    }

    /**
     * The same as `fork(fn)`, but with hooks that let the caller hand work to
     * the calling thread from places other than `handle()` and
     * `maybe_handle()`.
     *
     * @param fn A (blocking) function that should be called on another thread.
     * @param on_enter Called with the IO context that will run work on the
     *   calling thread once that context accepts work, before the calling
     *   thread starts blocking.
     * @param on_leave Called with that same IO context from the other thread
     *   after `fn` returns, right before the context stops accepting work.
     *   Anything posted to the context before this returns will still be run.
     *
     * @return The return value of `fn`.
     */
    template <std::invocable F, typename OnEnter, typename OnLeave>
    std::invoke_result_t<F> fork(F&& fn,
                                 OnEnter&& on_enter,
                                 OnLeave&& on_leave) {
        using Result = std::invoke_result_t<F>;

        // The function is called from another thread so we can handle calls to
        // `handle()`/`maybe_handle()` from this thread. That thread comes from
        // a pool. Starting a new thread for every call is slow, on the Wine
        // side in particular, and some plugins make thousands of these calls
        // in a row. This is done first so that failing to start a thread
        // leaves nothing behind.
        WorkerLease lease(*this);

        // This IO context will accept incoming calls from `handle()` and
        // `maybe_handle()` until the function returns. We keep these on a stack
        // as we need to support multiple levels of mutual recursion. This can
        // for instance happen during `IPlugView::attached() ->
        // IPlugFrame::resizeView() -> IPlugView::onSize()`.
        std::shared_ptr<asio::io_context> current_io_context =
            std::make_shared<asio::io_context>();
        {
            std::unique_lock lock(mutual_recursion_contexts_mutex_);
            mutual_recursion_contexts_.push_back(current_io_context);
        }

        // Instead of directly stopping the IO context, we'll reset this work
        // guard instead. This prevents us from accidentally cancelling any
        // outstanding tasks.
        auto work_guard = asio::make_work_guard(*current_io_context);
        on_enter(current_io_context);

        // An exception escaping the other thread would terminate the process,
        // so it's passed on to the calling thread instead
        std::optional<Result> response;
        std::exception_ptr error;
        auto call_fn = [&]() {
            try {
                response.emplace(fn());
            } catch (...) {
                error = std::current_exception();
            }

            // Stop accepting additional work to be run from the calling thread
            // once `fn` returns (and we'll likely have gotten a response from
            // the other side). By resetting the work guard we do not cancel any
            // pending tasks, but `current_io_context->run()` will stop blocking
            // eventually.
            on_leave(current_io_context);
            std::lock_guard lock(mutual_recursion_contexts_mutex_);
            work_guard.reset();
            mutual_recursion_contexts_.erase(std::find(
                mutual_recursion_contexts_.begin(),
                mutual_recursion_contexts_.end(), current_io_context));
        };

        // Everything `call_fn` refers to lives on this stack frame. The guard
        // waits for the worker to be done with it on every way out of this
        // function, including when the IO context below throws. A new thread
        // would have inherited this thread's scheduling, so the worker takes
        // that over for the duration of the call.
        WorkerDoneGuard done_guard(*lease.worker);
        lease.worker->start(call_fn, get_realtime_priority());

        // Accept work from the other thread until we receive a response, at
        // which point the context will be stopped
        current_io_context->run();

        lease.worker->wait();
        if (error) {
            std::rethrow_exception(error);
        }

        return std::move(*response);
    }

    /**
     * If another thread is currently calling `fork()`, then `fn` will be called
     * from that same thread. Otherwise `fn` will be called directly. See the
     * docstring on `MutualRecursionHelper`.
     *
     * @param fn The function to call on the mutual recursion thread, if that
     *   exists. This function may (indirectly) call `fork()` again to do nested
     *   mutual recursion.
     *
     * @return The result of `fn`, if it returns anything.
     *
     * @tparam F Some callable function that doesn't take any parameters.
     */
    template <std::invocable F>
    std::invoke_result_t<F> handle(F&& fn) {
        // If we're not currently engaged in some mutually recursive calling
        // sequence, then we'll execute the function on this thread
        if (const auto result = maybe_handle(std::forward<F>(fn))) {
            return *result;
        } else {
            return fn();
        }
    }

    /**
     * The same as `handle()`, but `fn` will only executed if we're currently
     * doing a mutually recursive function call through `fork()`. If no thread
     * is currently calling `fork()`, then this will return an `std::nullopt`
     * and `fn` won't be called and the caller must call `fn` itself.
     *
     * @see handle
     */
    template <std::invocable F>
    std::optional<std::invoke_result_t<F>> maybe_handle(F&& fn) {
        using Result = std::invoke_result_t<F>;

        std::unique_lock mutual_recursion_lock(
            mutual_recursion_contexts_mutex_);
        if (mutual_recursion_contexts_.empty()) {
            return std::nullopt;
        }

        // When this thread is the one running the innermost context, the
        // function runs right here. That used to happen inside
        // `asio::dispatch()` with the mutex still held, so a function that
        // started another mutually recursive call locked it a second time.
        asio::io_context& context = *mutual_recursion_contexts_.back();
        if (context.get_executor().running_in_this_thread()) {
            mutual_recursion_lock.unlock();
            return fn();
        }

        // The task has to be queued while the mutex is held. `fork()` removes
        // the context under the same mutex, and a task queued before that
        // still runs before the context's `run()` returns.
        std::packaged_task<Result()> do_call(std::forward<F>(fn));
        std::future<Result> do_call_response = do_call.get_future();
        asio::post(context, std::move(do_call));
        mutual_recursion_lock.unlock();

        return do_call_response.get();
    }

   private:
    /**
     * A thread that runs the functions passed to `fork()`, one at a time. It
     * is kept around after a call and reused for the next one.
     */
    class Worker {
       public:
        Worker() : thread_([this]() { run(); }) {}

        ~Worker() noexcept {
            {
                std::lock_guard lock(mutex_);
                stop_ = true;
            }
            wakeup_.notify_all();

            // `thread_` is joined when it is destroyed. It is the last member,
            // so that happens before the members it uses are gone.
        }

        Worker(const Worker&) = delete;
        Worker& operator=(const Worker&) = delete;

        /**
         * Run `task` on this worker's thread. `task` is not copied. It has to
         * stay alive until `wait()` has returned.
         *
         * @param task The function to run.
         * @param realtime_priority The `SCHED_FIFO` priority the thread should
         *   run `task` at, or a null value to run it without realtime
         *   scheduling.
         */
        template <typename Task>
        void start(Task& task, std::optional<int> realtime_priority) {
            {
                std::lock_guard lock(mutex_);
                task_ = &task;
                invoke_task_ = [](void* erased_task) {
                    (*static_cast<Task*>(erased_task))();
                };
                requested_priority_ = realtime_priority;
            }
            wakeup_.notify_all();
        }

        /**
         * Wait until the task passed to `start()` has finished and the thread
         * no longer touches it. Returns immediately if there is none.
         */
        void wait() noexcept {
            std::unique_lock lock(mutex_);
            wakeup_.wait(lock, [&]() { return task_ == nullptr; });
        }

       private:
        void run() noexcept {
            // The scheduling this thread currently has. It starts out with
            // whatever it inherited from the thread that created it.
            std::optional<int> current_priority = get_realtime_priority();

            std::unique_lock lock(mutex_);
            while (true) {
                wakeup_.wait(lock,
                             [&]() { return task_ != nullptr || stop_; });
                if (task_ == nullptr) {
                    return;
                }

                void* const task = task_;
                void (*const invoke_task)(void*) = invoke_task_;
                const std::optional<int> requested_priority =
                    requested_priority_;
                lock.unlock();

                if (requested_priority != current_priority) {
                    if (requested_priority) {
                        set_realtime_priority(true, *requested_priority);
                    } else {
                        set_realtime_priority(false);
                    }
                    current_priority = requested_priority;
                }

                // The tasks passed by `fork()` catch everything themselves
                invoke_task(task);

                lock.lock();
                task_ = nullptr;
                wakeup_.notify_all();
            }
        }

        std::mutex mutex_;
        /**
         * Signalled when a task is set, when a task has finished, and when the
         * worker should stop.
         */
        std::condition_variable wakeup_;
        void* task_ = nullptr;
        void (*invoke_task_)(void*) = nullptr;
        std::optional<int> requested_priority_;
        bool stop_ = false;

        /**
         * This has to be the last member. See the destructor.
         */
        Thread thread_;
    };

    /**
     * Takes a worker out of the pool, starting a new one if there is none, and
     * puts it back when the call is done.
     */
    struct WorkerLease {
        explicit WorkerLease(MutualRecursionHelper& helper)
            : helper(helper), worker(helper.acquire_worker()) {}

        ~WorkerLease() noexcept { helper.release_worker(std::move(worker)); }

        WorkerLease(const WorkerLease&) = delete;
        WorkerLease& operator=(const WorkerLease&) = delete;

        MutualRecursionHelper& helper;
        std::unique_ptr<Worker> worker;
    };

    /**
     * Waits for a worker to be done with its task when leaving a scope.
     */
    struct WorkerDoneGuard {
        explicit WorkerDoneGuard(Worker& worker) noexcept : worker(worker) {}

        ~WorkerDoneGuard() noexcept { worker.wait(); }

        WorkerDoneGuard(const WorkerDoneGuard&) = delete;
        WorkerDoneGuard& operator=(const WorkerDoneGuard&) = delete;

        Worker& worker;
    };

    std::unique_ptr<Worker> acquire_worker() {
        {
            std::lock_guard lock(idle_workers_mutex_);
            if (!idle_workers_.empty()) {
                std::unique_ptr<Worker> worker =
                    std::move(idle_workers_.back());
                idle_workers_.pop_back();

                return worker;
            }
        }

        return std::make_unique<Worker>();
    }

    void release_worker(std::unique_ptr<Worker> worker) noexcept {
        try {
            std::lock_guard lock(idle_workers_mutex_);
            idle_workers_.push_back(std::move(worker));
        } catch (...) {
            // The worker is stopped and joined when it goes out of scope here
        }
    }

    /**
     * These IO contexts will let us call functions from the thread that's
     * currently calling `fork()` while we're waiting for the passed function to
     * return. We need an entire stack of these to be able to support deeply
     * nested mutual recursion, how fun! If `fork()` is being called multiple
     * times from the same thread (in a mutual recursion sequence), this stack
     * will contain multiple IO contexts. In that case the last context is the
     * active one. If the stack is empty, then there's currently no mutual
     * recursion going on.
     */
    std::vector<std::shared_ptr<asio::io_context>> mutual_recursion_contexts_;
    std::mutex mutual_recursion_contexts_mutex_;

    /**
     * Workers that are not running a function for `fork()` at the moment.
     * Calls that overlap, nested or from different threads, each use their
     * own worker, so this grows to the largest number of calls that were ever
     * active at once. These are declared last so the threads are stopped
     * before anything else in this object is destroyed.
     */
    std::mutex idle_workers_mutex_;
    std::vector<std::unique_ptr<Worker>> idle_workers_;
};
