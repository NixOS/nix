#pragma once
///@file

#include "nix/util/error.hh"

#include <concepts>
#include <exception>
#include <optional>

namespace nix {

/**
 * An exception that can be copied without slicing it, by `throwClone`:
 * a `BaseError`.
 */
template<typename E>
concept CloneableException = requires(const E & e) { e.throwClone(); };

template<typename E>
class ExceptionPtrNullable;

/**
 * A `std::exception_ptr` known to hold an exception of type @p E, or of
 * a subclass of it. Unlike a copy of the `E`, it keeps the exception
 * whole, along with its dynamic type.
 *
 * Never null, like `ref` (as opposed to `std::shared_ptr`): for maybe an
 * exception, see `ExceptionPtrNullable`.
 */
template<typename E>
class ExceptionPtr
{
    std::exception_ptr ptr;

    /**
     * The exception object, which `ptr` keeps alive. (Rethrowing it, as
     * done to get at it, does not copy it.)
     */
    const E * object;

    ExceptionPtr(std::exception_ptr ptr, const E & object)
        : ptr(std::move(ptr))
        , object(&object)
    {
    }

public:
    /**
     * The exception being handled, @p caught, which must have been caught
     * as an `E`. To be called in its `catch` block.
     */
    static ExceptionPtr current(const E & caught)
    {
        return {std::current_exception(), caught};
    }

    /**
     * @p nullable, which must not be null, moved from (so without
     * touching the reference count).
     */
    explicit ExceptionPtr(ExceptionPtrNullable<E> && nullable);

    /**
     * @p ptr, if it holds an `E`.
     */
    static std::optional<ExceptionPtr> from(std::exception_ptr ptr)
    {
        try {
            std::rethrow_exception(ptr);
        } catch (const E & e) {
            return ExceptionPtr{std::move(ptr), e};
        } catch (...) {
            return std::nullopt;
        }
    }

    /**
     * One holding a copy of @p e, of its dynamic type, which @p modify
     * gets to change first, before anything else can see it.
     */
    template<typename F>
        requires CloneableException<E> && std::invocable<F, E &>
    static ExceptionPtr clone(const E & e, F && modify)
    {
        try {
            e.throwClone();
        } catch (E & copy) {
            std::forward<F>(modify)(copy);
            return current(copy);
        }
        unreachable();
    }

    /**
     * One holding a copy of @p e (as an @p E2).
     */
    template<typename E2>
        requires std::derived_from<E2, E>
    static ExceptionPtr make(E2 e)
    {
        return *from(std::make_exception_ptr(std::move(e)));
    }

    const E & operator*() const
    {
        return *object;
    }

    const E * operator->() const
    {
        return object;
    }

    const std::exception_ptr & get() const
    {
        return ptr;
    }

    /**
     * Whether the exceptions are equal, when they can be compared.
     */
    bool operator==(const ExceptionPtr & other) const
        requires std::equality_comparable<E>
    {
        return *object == *other.object;
    }

    /**
     * Throw the exception, as a copy if it is a `BaseError`, so that
     * handlers modifying what they catch (e.g. adding traces) leave this
     * one alone. See `rethrowExceptionCopy`.
     */
    [[noreturn]] void rethrow() const
    {
        /* Knowing the type, no need to rethrow it just to find out. */
        if constexpr (CloneableException<E>)
            object->throwClone();
        else
            rethrowExceptionCopy(ptr);
    }
};

/**
 * Like `ExceptionPtr`, but possibly null, like `std::shared_ptr` (as
 * opposed to `ref`). To get at the exception, check it is not null, and
 * make an `ExceptionPtr` out of it.
 */
template<typename E>
class ExceptionPtrNullable
{
    std::optional<ExceptionPtr<E>> ptr;

    friend class ExceptionPtr<E>;

public:
    ExceptionPtrNullable() = default;

    ExceptionPtrNullable(ExceptionPtr<E> ptr)
        : ptr(std::move(ptr))
    {
    }

    explicit operator bool() const
    {
        return ptr.has_value();
    }
};

template<typename E>
ExceptionPtr<E>::ExceptionPtr(ExceptionPtrNullable<E> && nullable)
    : ExceptionPtr([&]() -> ExceptionPtr {
        assert(nullable.ptr);
        auto ptr = std::move(*nullable.ptr);
        nullable.ptr.reset();
        return ptr;
    }())
{
}

} // namespace nix
