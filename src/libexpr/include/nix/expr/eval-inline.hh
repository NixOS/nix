#pragma once
///@file

#include "nix/expr/print.hh"
#include "nix/expr/eval.hh"
#include "nix/expr/eval-error.hh"
#include "nix/expr/eval-settings.hh"
#include <cmath>
#include <compare>
#include <exception>
#include <limits>

namespace nix {

/**
 * Note: Various places expect the allocated memory to be zeroed.
 */
[[gnu::always_inline]]
inline void * EvalMemory::allocBytes(size_t n)
{
    void * p;
#if NIX_USE_BOEHMGC
    p = GC_MALLOC(n);
#else
    p = calloc(n, 1);
#endif
    if (!p)
        throw std::bad_alloc();
    return p;
}

namespace detail {

inline std::partial_ordering compareIntFloat(NixInt i, NixFloat f)
{
    constexpr NixFloat minInt = std::numeric_limits<NixInt::Inner>::min();
    if (std::isnan(f))
        return std::partial_ordering::unordered;
    if (f < minInt)
        return std::partial_ordering::greater;
    if (f >= -minInt)
        return std::partial_ordering::less;

    auto whole = static_cast<NixInt::Inner>(f);
    if (auto cmp = i.value <=> whole; cmp != 0)
        return cmp;
    return static_cast<NixFloat>(whole) <=> f;
}

/**
 * @return count * sizeof(T) + N
 * @throws bad_alloc if the computation would overflow.
 */
template<typename T, std::size_t N>
[[gnu::always_inline]]
inline size_t checkedAllocSize(size_t count)
{
    size_t res = 0;

    if (__builtin_mul_overflow(count, sizeof(T), &res)) [[unlikely]]
        throw std::bad_alloc();

    if (__builtin_add_overflow(res, N, &res)) [[unlikely]]
        throw std::bad_alloc();

    return res;
}

} // namespace detail

template<typename T, std::size_t N>
[[gnu::always_inline]]
inline void * EvalMemory::allocBytes(size_t count)
{
    return allocBytes(detail::checkedAllocSize<T, N>(count));
}

[[gnu::always_inline]]
inline void * EvalMemory::allocBytesAtomic(size_t n)
{
    void * p = GC_MALLOC_ATOMIC(n);
    if (!p)
        throw std::bad_alloc();
    return p;
}

template<typename T, std::size_t N>
[[gnu::always_inline]]
inline void * EvalMemory::allocBytesAtomic(size_t count)
{
    return allocBytesAtomic(detail::checkedAllocSize<T, N>(count));
}

[[gnu::always_inline]]
Value * EvalMemory::allocValue()
{
#if NIX_USE_BOEHMGC
    /* Allocation cache for GC'd Value objects. Boehm GC is already a global resource, so thread_local is
       a natural solution. Multiple EvalState instances on the same thread will reuse the same cache. */
    static thread_local std::shared_ptr<void *> valueAllocCache{
        std::allocate_shared<void *>(traceable_allocator<void *>(), nullptr)};

    /* We use the boehm batch allocator to speed up allocations of Values (of which there are many).
       GC_malloc_many returns a linked list of objects of the given size, where the first word
       of each object is also the pointer to the next object in the list. This also means that we
       have to explicitly clear the first word of every object we take. */
    if (!*valueAllocCache) {
        *valueAllocCache = GC_malloc_many(sizeof(Value));
        if (!*valueAllocCache)
            throw std::bad_alloc();
    }

    /* GC_NEXT is a convenience macro for accessing the first word of an object.
       Take the first list item, advance the list to the next item, and clear the next pointer. */
    void * p = *valueAllocCache;
    *valueAllocCache = GC_NEXT(p);
    GC_NEXT(p) = nullptr;
#else
    void * p = allocBytes(sizeof(Value));
#endif

    stats.nrValues++;
    return (Value *) p;
}

[[gnu::always_inline]]
Env & EvalMemory::allocEnv(size_t size)
{
    stats.nrEnvs++;
    stats.nrValuesInEnvs += size;

    Env * env;

#if NIX_USE_BOEHMGC
    if (size == 1) {
        /* Allocation cache for size-1 Env objects. Boehm GC is already a global resource, so thread_local is
           a natural solution. Multiple EvalState instances on the same thread will reuse the same cache. */
        static thread_local std::shared_ptr<void *> env1AllocCache{
            std::allocate_shared<void *>(traceable_allocator<void *>(), nullptr)};
        /* see allocValue for explanations. */
        if (!*env1AllocCache) {
            *env1AllocCache = GC_malloc_many(sizeof(Env) + sizeof(Value *));
            if (!*env1AllocCache)
                throw std::bad_alloc();
        }

        void * p = *env1AllocCache;
        *env1AllocCache = GC_NEXT(p);
        GC_NEXT(p) = nullptr;
        env = (Env *) p;
    } else
#endif
        env = (Env *) allocBytes<Value *, sizeof(Env)>(size);

    /* We assume that env->values has been cleared by the allocator; maybeThunk() and lookupVar fromWith expect this. */

    return *env;
}

[[gnu::always_inline]]
void EvalState::forceValue(Value & v, const PosIdx pos)
{
    if (v.isThunk()) {
        Env * env = v.thunk().env;
        assert(env || v.isBlackhole());
        Expr * expr = v.thunk().expr;
        try {
            v.mkBlackhole();
            if (env) [[likely]]
                expr->eval(*this, *env, v);
            else
                ExprBlackHole::throwInfiniteRecursionError(*this, v);
        } catch (...) {
            handleEvalExceptionForThunk(env, expr, v, pos);
            throw;
        }
    } else if (v.isApp()) {
        Value savedApp = v;
        try {
            callFunction(*v.app().left, *v.app().right, v, pos);
        } catch (...) {
            handleEvalExceptionForApp(v, savedApp);
            throw;
        }
    } else if (v.isFailed()) {
        handleEvalFailed(v, pos);
    }
}

[[gnu::always_inline]]
inline void EvalState::forceAttrs(Value & v, const PosIdx pos, std::string_view errorCtx)
{
    forceAttrs(v, [&]() { return pos; }, errorCtx);
}

template<typename Callable>
[[gnu::always_inline]]
inline void EvalState::forceAttrs(Value & v, Callable getPos, std::string_view errorCtx)
{
    PosIdx pos = getPos();
    forceValue(v, pos);
    if (v.type() != nAttrs) {
        error<TypeError>("expected a set but found %1%: %2%", showType(v), ValuePrinter(*this, v, errorPrintOptions))
            .withTrace(pos, errorCtx)
            .debugThrow();
    }
}

[[gnu::always_inline]]
inline void EvalState::forceList(Value & v, const PosIdx pos, std::string_view errorCtx)
{
    forceValue(v, pos);
    if (!v.isList()) {
        error<TypeError>("expected a list but found %1%: %2%", showType(v), ValuePrinter(*this, v, errorPrintOptions))
            .withTrace(pos, errorCtx)
            .debugThrow();
    }
}

[[gnu::always_inline]]
inline CallDepth EvalState::addCallDepth(const PosIdx pos)
{
    if (callDepth > settings.maxCallDepth)
        error<StackOverflowError>().atPos(pos).debugThrow();

    return CallDepth(callDepth);
};

namespace detail {

// This function does not make the recursive call.
// It is not inlined, so that its locals take no space in the stack frames of the recursion.
// See "Stack frames of recursive functions" at `EvalState::addCallDepth`.
[[gnu::noinline, gnu::cold, noreturn]]
void throwToStringReturnError(EvalState & state, FormatString<2> fs, Value & v, const PosIdx pos);

// This function does not make the recursive call.
// It is not inlined, so that its locals take no space in the stack frames of the recursion.
// See "Stack frames of recursive functions" at `EvalState::addCallDepth`.
[[gnu::noinline, gnu::cold]]
void addPeelTrace(EvalState & state, Error & e, const PosIdx pos, std::string_view s);

// This function does not make the recursive call.
// It is not inlined, so that its locals take no space in the stack frames of the recursion.
// See "Stack frames of recursive functions" at `EvalState::addCallDepth`.
[[gnu::noinline, gnu::cold]]
void addPeelTrace(EvalState & state, Error & e, const PosIdx pos, FormatString<1> fs, Value & v);

/**
 * The slow path of `EvalState::peelToStringOutPath`: follow the `__toString`
 * and `outPath` attributes of `v`. `v` must be forced.
 */
template<typename Cb>
/* Not inlined, so that `EvalState::peelToStringOutPath` can be inlined into
   recursive functions like `printValueAsJSON` without wasting stack space in
   that recursive function when the value has nothing to peel.
   See "Stack frames of recursive functions" at `EvalState::addCallDepth`. */
[[gnu::noinline]]
std::invoke_result_t<Cb, Value *, bool> peelSlowPath(
    EvalState & state, const PosIdx pos, Value & v, bool checkToStringReturn, bool cameThroughToString, Cb && cb)
{
    auto vType = v.type();
    if (vType != nAttrs) {
        /* Trivially string-coercible types (i.e. coerceMore = false compatible)
           get to return happily.
           String and path terminate happily. External needs to be handled
           by caller. E.g. `printValueAsJSON` routes to `ExternalValueBase::printValueAsJSON`,
           `coerceToString` to `ExternalValueBase::coerceToString`).
           Everything else violates the "`__toString` returns a
           string" contract.
           */
        if (checkToStringReturn && cameThroughToString && vType != nString && vType != nPath && vType != nExternal)
            throwToStringReturnError(state, "`__toString` should return a string, but got %1%: %2%", v, pos);
        return std::forward<Cb>(cb)(&v, cameThroughToString);
    }
    if (auto i = v.attrs()->get(state.s.toString)) {
        Value & v1 = *state.allocValue();
        try {
            state.callFunction(*i->value, v, v1, i->pos);
        } catch (Error & e) {
            addPeelTrace(state, e, i->pos, "while calling the `__toString` attribute");
            throw;
        }
        try {
            auto _level = state.addCallDepth(pos);
            state.forceValue(v1, i->pos);
            return peelSlowPath(
                state, i->pos, v1, checkToStringReturn, /*cameThroughToString=*/true, std::forward<Cb>(cb));
        } catch (Error & e) {
            addPeelTrace(state, e, i->pos, "while %s the result of the `__toString` attribute", v1);
            throw;
        }
    }
    if (auto i = v.attrs()->get(state.s.outPath)) {
        try {
            state.forceValue(*i->value, i->pos);
            auto _level = state.addCallDepth(pos);
            return peelSlowPath(
                state, i->pos, *i->value, checkToStringReturn, cameThroughToString, std::forward<Cb>(cb));
        } catch (Error & e) {
            addPeelTrace(state, e, i->pos, "while %s the `outPath` attribute", *i->value);
            throw;
        }
    }
    /* Can't peel more. (no `__toString`, no `outPath`).
       If we came through a `__toString` call at any depth, this violates
       the string-return contract. (usually not enforced) */
    if (checkToStringReturn && cameThroughToString)
        throwToStringReturnError(state, "`__toString` must return a string, but got %1%: %2%", v, pos);
    return std::forward<Cb>(cb)(&v, cameThroughToString);
}

} // namespace detail

template<typename Cb>
std::invoke_result_t<Cb, Value *, bool>
EvalState::peelToStringOutPath(const PosIdx pos, Value & v, bool checkToStringReturn, Cb && cb)
{
    forceValue(v, pos);
    if (v.type() != nAttrs || !(v.attrs()->get(s.toString) || v.attrs()->get(s.outPath)))
        /* Nothing to peel. */
        return std::forward<Cb>(cb)(&v, /*cameThroughToString=*/false);
    return detail::peelSlowPath(
        *this, pos, v, checkToStringReturn, /*cameThroughToString=*/false, std::forward<Cb>(cb));
}

} // namespace nix
