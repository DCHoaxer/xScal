#pragma once

#include <mutex>

namespace sf::platform {

// std::mutex::lock can throw std::system_error. Locking through one noexcept
// function keeps the terminate path in a single place, so noexcept callers
// that only lock and unlock carry no unwind tables of their own.
[[gnu::noinline]] inline void LockMutex(std::mutex& mutex) noexcept {
    mutex.lock();
}

// Scoped lock for noexcept functions. Locks in the constructor and unlocks in
// the destructor, like std::scoped_lock with one mutex.
class MutexLock final {
public:
    explicit MutexLock(std::mutex& mutex) noexcept : mutex_{mutex} {
        LockMutex(mutex_);
    }

    ~MutexLock() {
        mutex_.unlock();
    }

    MutexLock(const MutexLock&) = delete;
    MutexLock& operator=(const MutexLock&) = delete;

private:
    std::mutex& mutex_;
};

}
