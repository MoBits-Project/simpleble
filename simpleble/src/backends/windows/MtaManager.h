#pragma once

#include <winrt/base.h>
#include <atomic>
#include <condition_variable>
#include <functional>
#include <future>
#include <mutex>
#include <queue>
#include <stdexcept>
#include <thread>
#include <simpleble/Config.h>

namespace SimpleBLE {
    namespace WinRT {
class MtaManager {
public:
    static MtaManager& get() {
        static MtaManager instance;
        return instance;
    }

    void submit_task(std::function<void()> task);
    void stop();

    // Bond ceremonies can wait for system UI. Run them on a separate MTA
    // thread while the ordinary BLE execution domain continues to service I/O.
    template <typename T>
    T execute_on_separate_mta(std::function<T()> task) {
        if (in_serialized_task()) {
            throw std::logic_error("Cannot wait for a separate MTA from a serialized BLE task");
        }
        auto result = std::async(std::launch::async, [task = std::move(task)] {
            winrt::init_apartment(winrt::apartment_type::multi_threaded);
            struct Apartment {
                ~Apartment() { winrt::uninit_apartment(); }
            } apartment;
            return task();
        });
        return result.get();
    }

    template<typename T>
    T execute_sync(std::function<T()> task) {
        // The opt-out mode still needs one serialized execution domain: BLE
        // callbacks and public calls otherwise access WinRT connection state
        // concurrently on their respective caller threads. A recursive mutex
        // preserves synchronous callback re-entry without a self-deadlock.
        if (!Config::WinRT::experimental_use_own_mta_apartment) {
            std::lock_guard<std::recursive_mutex> lock(inline_task_mutex_);
            InlineTaskScope scope;
            try {
                return task();
            } catch (...) {
                throw;
            }
        }

        // A WinRT callback can re-enter from the managed MTA worker itself.
        // Queueing and waiting on that current worker would deadlock.
        if (std::this_thread::get_id() == mta_thread_id_) {
            try {
                return task();
            } catch (...) {
                throw;
            }
        }

        // Move the promise into the lambda to extend its lifetime
        auto result_promise = std::make_shared<std::promise<T>>(); // Use shared_ptr to manage lifetime
        auto result_future = result_promise->get_future();
        submit_task([promise = std::move(result_promise), task]() {
            try {
                T result = task();
                promise->set_value(result);
            } catch (...) {
                promise->set_exception(std::current_exception());
            }
        });
        return result_future.get();
    }

    void execute_sync(std::function<void()> task) {
        // See the templated overload above for opt-out serialization.
        if (!Config::WinRT::experimental_use_own_mta_apartment) {
            std::lock_guard<std::recursive_mutex> lock(inline_task_mutex_);
            InlineTaskScope scope;
            try {
                task();
                return;
            } catch (...) {
                throw;
            }
        }

        // See the templated overload above for managed-worker re-entry.
        if (std::this_thread::get_id() == mta_thread_id_) {
            try {
                task();
                return;
            } catch (...) {
                throw;
            }
        }

        // Move the promise into the lambda to extend its lifetime
        auto result_promise = std::make_shared<std::promise<void>>(); // Use shared_ptr to manage lifetime
        auto result_future = result_promise->get_future();
        submit_task([promise = std::move(result_promise), task]() {
            try {
                task();
                promise->set_value();
            } catch (...) {
                promise->set_exception(std::current_exception());
            }
        });
        result_future.get();
    }

private:
    inline static thread_local bool inside_inline_task_ = false;

    struct InlineTaskScope {
        const bool previous = inside_inline_task_;
        InlineTaskScope() { inside_inline_task_ = true; }
        ~InlineTaskScope() { inside_inline_task_ = previous; }
    };

    bool in_serialized_task() const {
        return inside_inline_task_ || std::this_thread::get_id() == mta_thread_id_;
    }

    MtaManager();
    ~MtaManager();
    MtaManager(const MtaManager&) = delete;
    MtaManager& operator=(const MtaManager&) = delete;

    std::thread mta_thread_;
    std::thread::id mta_thread_id_;
    std::recursive_mutex inline_task_mutex_;
    std::mutex task_mutex_;
    std::condition_variable task_cv_;
    std::queue<std::function<void()>> task_queue_;
    std::atomic<bool> running_{true};

        void mta_thread_func();
    };
}  // namespace WinRT
}  // namespace SimpleBLE
