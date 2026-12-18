#pragma once
///@file

#include "nix/store/path-info.hh"
#include "nix/store/remote-fs-accessor.hh"
#include "nix/store/store-api.hh"
#include "nix/util/configuration.hh"
#include "nix/util/error.hh"
#include "nix/util/repair-flag.hh"
#include "nix/util/serialise.hh"
#include "nix/util/types.hh"
#include "nix/util/url.hh"
#include "nix/store/filetransfer.hh"
#include <atomic>

namespace nix {

struct OciStoreConfig : public std::enable_shared_from_this<OciStoreConfig>, virtual StoreConfig
{
private:
    void anchor() override;

public:
    OciStoreConfig(const Params & params)
        : StoreConfig(params, FilePathType::Unix)
    {}

    OciStoreConfig(ParsedURL uri, const Params & params);

    /**
     * Base uri for the repository.
     *
     * oci://myregistry.com/path/to/repository is translated into
     * https://myregistry.com/v2/path/to/repository
     */
    ParsedURL repositoryBaseUri;

    /**
     * Path to repository including host, e.g. myregistry.com/path/to/repository
     */
    std::string pathToRepository;

    /**
     * Contents of the `Authorization` header.
     */
    std::optional<std::string> authorization;

    // TODO: Should this one be called `scheme` instead, analogous to the s3 binary cache store?
    //       Kubernetes Helm has the --plain-http flag when pushing/pulling Helm charts to OCI registries
    Setting<bool> plainHttp{
        this, false, "plain-http", "Whether to use HTTP instead of HTTPS to connect to the registry."};

    Setting<std::optional<AbsolutePath>> authFile{
        this, std::nullopt, "auth-file", "Additional containers-auth.json to use for searching credentials"};

    // Adopted from BinaryCacheStore
    Setting<std::optional<AbsolutePath>> localNarCache{
        this,
        std::nullopt,
        "local-nar-cache",
        "Path to a local cache of NARs fetched from this OCI repository, used by commands such as `nix store cat`."};

    static const std::string name()
    {
        return "OCI Store";
    }

    static std::string doc();

    static StringSet uriSchemes()
    {
        return {"oci"};
    }

    ref<Store> openStore() const override;

    StoreReference getReference() const override
    {
        return {
            .variant =
                StoreReference::Specified{
                    .scheme = *uriSchemes().begin(),
                    .authority = pathToRepository
                },
            .params = getQueryParams(),
        };
    }

    static std::optional<ExperimentalFeature> experimentalFeature()
    {
        return Xp::OciStore;
    }
};

struct OciAuthFile {
private:
    // TODO: Support all the various authentication schemes supported by the
    //       containers-auth.json.
    // For now, only `auth` is implemented (= basic auth).
    // For more details, see https://manpages.ubuntu.com/manpages/jammy/man5/containers-auth.json.5.html.
    StringMap auths;

public:
    OciAuthFile(StringMap auths) : auths(auths) {}

    /**
     * Lookup the `auth` field from this `OciAuthFile`.
     *
     * The repository path must be of the form myregistry.com/path/to/repo.
     *
     * Returns std::nullopt if no auth could be found. The caller is advised
     * to search further by calling `lookupAuth()` on `OciAuthFile`s in other
     * search paths.
     */
    std::optional<std::string> lookupAuth(std::string_view repositoryPath) const;

    static OciAuthFile fromJSON(nlohmann::json const& json);
    static OciAuthFile readFromFile(std::filesystem::path const& path);

    /**
     * Lists the standard search paths where `OciAuthFile`s can be found.
     *
     * For more details, see https://manpages.ubuntu.com/manpages/jammy/man5/containers-auth.json.5.html.
     */
    static std::vector<std::filesystem::path> listSearchPaths(
        std::optional<std::filesystem::path> extraPath = std::nullopt
    );
};

struct OciNixManifest {
    friend struct OciStore;

private:
    static constexpr std::string_view mediaTypeOciImageManifest = "application/vnd.oci.image.manifest.v1+json";

    // TODO: Made up media types, register with IANA?
    static constexpr std::string_view mediaTypeNixOciManifest = "application/vnd.nix.oci.manifest.v1+json";
    static constexpr std::string_view mediaTypeNixPathInfo    = "application/vnd.nix.pathinfo.v2+json";
    static constexpr std::string_view mediaTypeNixArchive     = "application/x-nix-archive";

public:
    Hash pathInfoHash;
    std::uint64_t pathInfoSize;

    Hash narHash;
    std::uint64_t narSize;

    nlohmann::json toJSON() const;
    static OciNixManifest fromJSON(nlohmann::json const& json);
};

MakeError(OciNixManifestError, Error);


/**
 * A store that reads and writes NARs into a generic OCI registry.
 */
struct OciStore : virtual Store
{
    using Config = OciStoreConfig;

    ref<const Config> config;

    OciStore(ref<const Config> config, ref<FileTransfer> fileTransfer = getFileTransfer());

private:
    void anchor() override;

protected:
    void queryPathInfoUncached(
        const StorePath & path, Callback<std::shared_ptr<const ValidPathInfo>> callback) noexcept override;

    void queryRealisationUncached(
        const DrvOutput &, Callback<std::shared_ptr<const UnkeyedRealisation>> callback) noexcept override;

    /**
     * Adopted from BinaryCacheStore.
     */
    ref<RemoteFSAccessor> getRemoteFSAccessor(bool requireValidPath = true);

    void narFromPath(const StorePath &path, Sink &sink) override;

    ref<const ValidPathInfo> addToStoreCommon(
        Source & narSource,
        RepairFlag repair,
        CheckSigsFlag checkSigs,
        fun<ValidPathInfo(HashResult)> mkInfo);

public:
    std::optional<StorePath> queryPathFromHashPart(const std::string & hashPart) override;

    void addToStore(const ValidPathInfo & info, Source & narSource, RepairFlag repair, CheckSigsFlag checkSigs) override;

    StorePath addToStoreFromDump(
        Source & dump,
        std::string_view name,
        FileSerialisationMethod dumpMethod,
        ContentAddressMethod hashMethod,
        HashAlgorithm hashAlgo,
        const StorePathSet & references,
        RepairFlag repair) override;

    void registerDrvOutputUnchecked(const Realisation & output) override;

    ref<SourceAccessor> getFSAccessor(bool requireValidPath) override;

    std::shared_ptr<SourceAccessor> getFSAccessor(const StorePath & path, bool requireValidPath) override;

    std::optional<TrustedFlag> isTrustedClient() override;

protected:
    ref<FileTransfer> fileTransfer;
    std::atomic_flag fallbackToPostThenPut = ATOMIC_FLAG_INIT;

    /**
     * Download a manifest from the repository given its tag.
     *
     * Only valid `OciNixManifest`s are returned, otherwise an exception is
     * passed through the callback.
     */
    void downloadManifest(
        std::string tag,
        Callback<OciNixManifest> callback
    ) noexcept;

    /**
     * Download a blob from the repository given its hash.
     *
     * Note that typical OCI registries only support SHA256 as the hash algorithm.
     */
    void downloadBlob(Hash const& hash, Sink& sink);

    /**
     * Wrapper around `downloadBlob()` that parses the blob as an `UnkeyedValidPathInfo`.
     */
    void downloadBlobAsPathInfo(
        Hash const& hash,
        Callback<UnkeyedValidPathInfo> callback
    ) noexcept;

    /**
     * Upload a blob to the repository.
     *
     * The `hash` must match the actual result when hashing `source`.
     * Should there be a mismatch, the OCI registry will reject the upload as
     * per the OCI distribution specification.
     *
     * Note that typical OCI registries only support SHA256 as the hash algorithm.
     */
    void uploadBlob(
        Hash const& hash,
        RestartableSource& source,
        std::uint64_t sizeHint,
        bool force,
        Callback<std::optional<FileTransferResult>> callback
    ) noexcept;

    /**
     * Wrapper around `uploadBlob()` that takes an `UnkeyedValidPathInfo`.
     */
    void uploadPathInfoBlob(
        HashAlgorithm algo,
        UnkeyedValidPathInfo const& pathInfo,
        bool force,
        Callback<std::pair<Hash, std::uint64_t>> callback
    ) noexcept;

    /**
     * Checks whether, given its hash, a blob exists in the repository.
     */
    void checkBlobExists(
        Hash const& hash,
        Callback<bool> callback
    ) noexcept;

    /**
     * Uploads a blob using either of the two monolithic upload methods described
     * in the OCI specification.
     *
     * This function prefers the "Single POST" method and falls back to the "POST then PUT"
     * method, should the first one be unavailable.
     *
     * A global flag `fallbackToPostThenPut` is set once, shall "Single POST"
     * be unavailable. This way, future callers will not run attempt the "Single POST" method
     * repeatedly.
     */
    void uploadBlobAutoMethod(
        Hash const& hash,
        RestartableSource& source,
        std::uint64_t sizeHint,
        Callback<FileTransferResult> callback
    ) noexcept;

    /**
     * Uploads a blob using the "POST then PUT" (as per OCI specification) method.
     */
    void uploadBlobPostThenPut(
        Hash const& hash,
        RestartableSource& source,
        std::uint64_t sizeHint,
        Callback<FileTransferResult> callback
    ) noexcept;

    /**
     * Determine the upload location for a blob using the "POST then PUT" method.
     *
     * This function is utilized by the `uploadBlobPostThenPut()` function.
     */
    void determineBlobUploadLocation(
        Hash const& hash,
        Callback<ParsedURL> callback
    ) noexcept;

    /**
     * Upload a blob to a specific upload location obtained through `determineBlobUploadLocation()`.
     *
     * This function is utilized by the `uploadBlobPostThenPut()` function.
     */
    void uploadBlobToLocation(
        ParsedURL uploadLocation,
        RestartableSource& source,
        std::uint64_t sizeHint,
        Callback<FileTransferResult> callback
    ) noexcept;

    /**
     * Uploads a blob using the "Single POST" (as per OCI specification) method.
     *
     * Note that registries are not required to implement this method.
     */
    void uploadBlobSinglePost(
        Hash const& hash,
        RestartableSource& source,
        std::uint64_t sizeHint,
        Callback<FileTransferResult> callback
    ) noexcept;

    /**
     * Upload a manifest (specifically, an `OciNixManifest`) to the repository under a
     * specific tag.
     *
     * The callback receives the hash of the manifest as uploaded to the repository.
     */
    void uploadManifest(
        std::string tag,
        OciNixManifest const& manifest,
        Callback<Hash> callback
    ) noexcept;
};

MakeError(OciStoreError, Error);

} // namespace nix
