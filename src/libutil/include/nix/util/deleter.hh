#pragma once

namespace nix {

/**
 * A helper for `std::unique_ptr` that ensures that C APIs that require manual memory management get properly freed. The
 * template parameter `del` is a function that takes a pointer and frees it.
 */
template<auto del>
struct Deleter
{
    template<typename T>
    void operator()(T * p) const
    {
        del(p);
    };
};

/**
 * A helper for working with C API functions that accept an out-parameter pointer that should
 * be stored in a unique_ptr.
 */
template<typename T>
struct Setter
{
    T & t;
    typename T::pointer p = nullptr;

    Setter(T & t)
        : t(t)
    {
    }

    ~Setter()
    {
        if (p)
            t = T(p);
    }

    operator typename T::pointer *()
    {
        return &p;
    }
};

} // namespace nix
