#pragma once

#include "nix/util/error.hh"
#include "nix/util/deleter.hh"

#include <openssl/bn.h>
#include <openssl/ecdsa.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/params.h>

#include <memory>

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

namespace openssl {

using EVPMdCtx = std::unique_ptr<::EVP_MD_CTX, Deleter<::EVP_MD_CTX_free>>;
using EVPPKeyCtx = std::unique_ptr<::EVP_PKEY_CTX, Deleter<::EVP_PKEY_CTX_free>>;
using EVPPKey = std::unique_ptr<::EVP_PKEY, Deleter<::EVP_PKEY_free>>;
using BigNum = std::unique_ptr<::BIGNUM, Deleter<::BN_free>>;
using ECDSASig = std::unique_ptr<::ECDSA_SIG, Deleter<::ECDSA_SIG_free>>;
using OSSLParams = std::unique_ptr<::OSSL_PARAM, Deleter<::OSSL_PARAM_free>>;

} // namespace openssl

} // namespace nix
