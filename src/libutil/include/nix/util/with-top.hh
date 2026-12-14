#pragma once
///@file

#include <compare>
#include <functional>
#include <optional>
#include <type_traits>
#include <utility>

namespace nix {

/**
 * An optional `T` whose empty state is the *greatest* value rather than
 * the least.
 *
 * `std::optional` orders `std::nullopt` below every value, so it adjoins
 * a bottom element to `T`'s order (`WithBot` in the terminology of Lean's
 * Mathlib). This adjoins a top element instead (`WithTop`): the empty
 * state sorts after every value. That is the right shape for a deadline
 * or a limit, where "none" means "never" or "unbounded", and the nearest
 * of several is simply their `std::min`.
 *
 * This wraps a `std::optional` rather than inheriting from it, so that
 * none of `std::optional`'s own comparisons, which order the empty state
 * first, can apply to it.
 */
template<typename T>
class WithTop
{
    std::optional<T> inner;

public:
    WithTop() = default;

    WithTop(std::nullopt_t) {}

    WithTop(T value)
        : inner(std::move(value))
    {
    }

    bool has_value() const
    {
        return inner.has_value();
    }

    explicit operator bool() const
    {
        return inner.has_value();
    }

    const T & operator*() const
    {
        return *inner;
    }

    T & operator*()
    {
        return *inner;
    }

    const T * operator->() const
    {
        return &*inner;
    }

    T * operator->()
    {
        return &*inner;
    }

    /**
     * As `std::optional::transform`, keeping the empty state (and so the
     * ordering).
     */
    template<typename F>
    WithTop<std::remove_cvref_t<std::invoke_result_t<F, const T &>>> transform(F && f) const
    {
        if (inner)
            return std::invoke(std::forward<F>(f), *inner);
        return std::nullopt;
    }

    friend std::compare_three_way_result_t<T> operator<=>(const WithTop & a, const WithTop & b)
    {
        using R = std::compare_three_way_result_t<T>;
        if (a.inner && b.inner)
            return R(*a.inner <=> *b.inner);
        /* The one with a value is the lesser; two empties are equal. */
        return R(b.has_value() <=> a.has_value());
    }

    friend bool operator==(const WithTop & a, const WithTop & b)
    {
        return a.inner == b.inner;
    }
};

} // namespace nix
