#pragma once
///@file

#include <boost/compat/move_only_function.hpp>
#include <cassert>
#include <future>
#include <stdexcept>

namespace nix {

/**
 * A callback is a wrapper around a lambda that accepts a valid of
 * type T or an exception. (We abuse std::future<T> to pass the value or
 * exception.)
 */
template<typename T>
class Callback
{
public:
    using Function = boost::compat::move_only_function<void(std::future<T>)>;

private:
    Function fun;
    std::atomic_flag done = ATOMIC_FLAG_INIT;

public:

    Callback(Function fun)
        : fun(std::move(fun))
    {
        if (!this->fun)
            throw std::invalid_argument("null callable passed to Callback");
    }

    Callback(Callback && callback) noexcept(std::is_nothrow_move_constructible_v<Function>)
        : fun(std::move(callback.fun))
    {
        auto prev = callback.done.test_and_set();
        if (prev)
            done.test_and_set();
    }

    void operator()(T && t) noexcept
    {
        auto prev = done.test_and_set();
        assert(!prev);
        std::promise<T> promise;
        promise.set_value(std::move(t));
        fun(promise.get_future());
    }

    void rethrow(const std::exception_ptr & exc = std::current_exception()) noexcept
    {
        auto prev = done.test_and_set();
        assert(!prev);
        std::promise<T> promise;
        promise.set_exception(exc);
        fun(promise.get_future());
    }
};

} // namespace nix
