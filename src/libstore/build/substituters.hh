#pragma once
///@file

#include "nix/store/build/goal.hh"
#include "nix/store/build/worker.hh"
#include "nix/store/store-api.hh"
#include "nix/store/worker-settings.hh"
#include "nix/util/logging.hh"

#include <exception>
#include <list>
#include <optional>
#include <concepts>
#include <type_traits>
#include <utility>

namespace nix {

using Substituters = std::list<ref<Store>>;

/**
 * The outcome of @ref findFromSubstituters.
 */
template<typename T>
struct SubstituterSearch
{
    /**
     * What the query returned for the substituter that had it, or a
     * falsy value if none did.
     */
    T found{};

    /**
     * Whether some substituter failed to answer (as opposed to not
     * having it). Such an error is thrown instead if nothing was found
     * and `fallback` is not set.
     */
    bool someFailed = false;
};

/**
 * Try the substituters in order until `query` finds what is wanted,
 * which it signals by returning something truthy.
 *
 * An error from a substituter is deferred: it is logged when the next
 * one is tried, and the last one is thrown if nothing was found and the
 * `fallback` setting is off; with it on, it is logged.
 */
template<typename T>
asio::awaitable<SubstituterSearch<T>> findFromSubstituters(Worker & worker, const Substituters & subs, auto && query)
    requires std::same_as<std::invoke_result_t<decltype(query), ref<Store>>, asio::awaitable<T>>
             && std::constructible_from<bool, const T &> && std::default_initializable<T>
{
    SubstituterSearch<T> res;
    /* Kept as an `std::exception_ptr`, not an `Error`, so that it is
       rethrown with its own type. */
    std::exception_ptr lastStoresException;

    auto logLastStoresException = [&] {
        try {
            std::rethrow_exception(std::exchange(lastStoresException, nullptr));
        } catch (Error & e) {
            logError(e.info());
        }
    };

    for (auto & sub : subs) {
        if (lastStoresException)
            logLastStoresException();

        try {
            res.found = co_await query(sub);
        } catch (Error &) {
            res.someFailed = true;
            lastStoresException = std::current_exception();
            continue;
        }

        if (res.found)
            co_return res;
    }

    if (lastStoresException) {
        if (!worker.settings.tryFallback)
            std::rethrow_exception(lastStoresException);
        logLastStoresException();
    }

    co_return res;
}

} // namespace nix
