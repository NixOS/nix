#include "nix/util/signals.hh"
#include "nix/util/sync.hh"
#include "nix/util/util.hh"

#include "signals-private.hh"

namespace nix {

void Interrupted::anchor() {}

void Cancelled::anchor() {}

static thread_local std::function<bool()> interruptCheck;

namespace detail {

std::atomic<size_t> interruptState = 0;

bool isInterruptedSlow()
{
    return static_cast<bool>(interruptCheck) && interruptCheck();
}

void checkInterruptSlow()
{
    /* Block user interrupts while an exception is being handled.
       Throwing an exception while another exception is being handled
       kills the program! */
    if (isInterrupted() && !std::uncaught_exceptions()) {
        throw Interrupted("interrupted by the user");
    }
}

} // namespace detail

InterruptCallback::~InterruptCallback() {}

namespace {

/* We keep track of signal callbacks using integer tokens, so we can iterate
   safely without having to lock the data structure while executing arbitrary
   functions.
 */
struct SignalCallbacks
{
    typedef int64_t Token;

    /* We use unique tokens so that we can't accidentally delete the wrong
       handler because of an erroneous double delete. */
    Token nextToken = 0;

    /* Each per-signal map is used as a list, see SignalCallbacks comment. */
    std::map<SignalType, std::map<Token, fun<void()>>> callbacks;
};

/* Required to avoid static initialization order fiasco. This allows global
   objects to safely register callbacks. */
static Sync<SignalCallbacks> & getSignalCallbacks()
{
    /* Intentionally leak, according to the Construct On First Use Idiom.
       An alternative is to use the Nifty Counter Idiom, but
       SignalCallbacks' destructor is not very important. */
    static Sync<SignalCallbacks> * _signalCallbacks = new Sync<SignalCallbacks>();
    return *_signalCallbacks;
}

/* Held while looking up and running a callback, and while deregistering
   one, so that deregistration waits for running callbacks. This is
   necessary because callbacks typically refer to objects that are
   destroyed right after deregistration. */
static std::mutex & getCallbackMutex()
{
    static std::mutex * callbackMutex = new std::mutex();
    return *callbackMutex;
}

} // namespace

namespace detail {

void triggerSignalCallbacks(SignalType type)
{
    SignalCallbacks::Token i = 0;
    while (true) {
        std::lock_guard callbackLock(getCallbackMutex());
        std::function<void()> callback;
        {
            auto signalCallbacks(getSignalCallbacks().lock());
            auto it = signalCallbacks->callbacks.find(type);
            if (it == signalCallbacks->callbacks.end())
                break;
            auto lb = it->second.lower_bound(i);
            if (lb == it->second.end())
                break;

            callback = lb->second;
            i = lb->first + 1;
        }

        try {
            callback();
        } catch (...) {
            ignoreExceptionInDestructor();
        }
    }
}

} // namespace detail

void triggerInterrupt()
{
    setInterrupted(true);
    detail::triggerSignalCallbacks(SignalType::Int);
}

namespace {

/* RAII helper to automatically deregister a callback. */
struct InterruptCallbackImpl final : InterruptCallback
{
    SignalType type;
    SignalCallbacks::Token token;

    InterruptCallbackImpl(SignalType type, SignalCallbacks::Token token)
        : type(type)
        , token(token)
    {
    }

    InterruptCallbackImpl(InterruptCallbackImpl &&) = delete;
    InterruptCallbackImpl(const InterruptCallbackImpl &) = delete;
    InterruptCallbackImpl & operator=(InterruptCallbackImpl &&) = delete;
    InterruptCallbackImpl & operator=(const InterruptCallbackImpl &) = delete;

    ~InterruptCallbackImpl() override
    {
        std::lock_guard callbackLock(getCallbackMutex());
        auto signalCallbacks(getSignalCallbacks().lock());
        signalCallbacks->callbacks[type].erase(token);
    }
};

} // namespace

std::unique_ptr<InterruptCallback> createSignalCallback(SignalType type, fun<void()> callback)
{
    auto signalCallbacks(getSignalCallbacks().lock());
    auto token = signalCallbacks->nextToken++;
    signalCallbacks->callbacks[type].emplace(token, callback);
    return std::make_unique<InterruptCallbackImpl>(type, token);
}

std::unique_ptr<InterruptCallback> createInterruptCallback(fun<void()> callback)
{
    return createSignalCallback(SignalType::Int, std::move(callback));
}

ScopedInterruptCheck::ScopedInterruptCheck(fun<bool()> check)
    : previous(interruptCheck)
{
    interruptCheck = [previous = previous, check = std::move(check)] { return (previous && previous()) || check(); };
    detail::interruptState.fetch_add(detail::scopedCheckStep, std::memory_order_relaxed);
}

ScopedInterruptCheck::~ScopedInterruptCheck()
{
    interruptCheck = std::move(previous);
    detail::interruptState.fetch_sub(detail::scopedCheckStep, std::memory_order_relaxed);
}

} // namespace nix
