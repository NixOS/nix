#pragma once

#include "nix/util/error.hh"

#include <openssl/err.h>

namespace nix {

struct OpenSSLError final : public CloneableError<OpenSSLError, Error>
{
    static unsigned long captureError()
    {
        unsigned long e = ::ERR_get_error();
        assert(e); /* Just as a precaution. */
        ::ERR_clear_error();
        return e;
    }

    static std::string getErrorReason(unsigned long e)
    {
        const char * reason = ::ERR_reason_error_string(e);
        if (reason)
            return reason;
        return fmt("error code = %d", e);
    }

    template<typename... Ts>
    OpenSSLError(unsigned long e, FormatString<sizeof...(Ts) + 1> fs, const Ts &... args)
        : CloneableError(HintFmt(fs, args..., getErrorReason(e)))
    {
    }

    template<typename... Ts>
    OpenSSLError(FormatString<sizeof...(Ts) + 1> fs, const Ts &... args)
        : OpenSSLError(captureError(), fs, args...)
    {
    }

    void anchor() override;
};

} // namespace nix
