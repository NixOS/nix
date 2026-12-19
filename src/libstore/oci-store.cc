#include "nix/store/oci-store.hh"
#include "nix/store/filetransfer.hh"
#include "nix/store/path-info.hh"
#include "nix/store/path.hh"
#include "nix/store/realisation.hh"
#include "nix/store/remote-fs-accessor.hh"
#include "nix/store/store-api.hh"
#include "nix/store/store-registration.hh"
#include "nix/util/archive.hh"
#include "nix/util/environment-variables.hh"
#include "nix/util/error.hh"
#include "nix/util/file-content-address.hh"
#include "nix/util/file-system.hh"
#include "nix/util/hash.hh"
#include "nix/util/logging.hh"
#include "nix/util/nar-listing.hh"
#include "nix/util/ref.hh"
#include "nix/util/repair-flag.hh"
#include "nix/util/serialise.hh"
#include "nix/util/source-accessor.hh"
#include "nix/util/callback.hh"
#include "nix/util/types.hh"
#include "nix/util/url.hh"

#include <atomic>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <memory>
#include <nlohmann/json.hpp>

namespace nix {

void OciStoreConfig::anchor() {}
void OciStore::anchor() {}
void OciStoreError::anchor() {}
void OciNixManifestError::anchor() {}

OciStoreConfig::OciStoreConfig(ParsedURL uri, const Params & params)
    : StoreConfig(params, FilePathType::Unix)
    , repositoryBaseUri(std::move(uri))
{
    if (!repositoryBaseUri.authority || repositoryBaseUri.authority->host.empty())
        throw UsageError("`%s` Store requires a non-empty authority in Store URL", uri.scheme);

    pathToRepository = repositoryBaseUri.renderAuthorityAndPath();

    // inject `v2` path segment before repository part
    // ParsedURL requires the first path segment to be an empty string, so we have to insert
    // the `v2` after index 0.
    assert(!repositoryBaseUri.path.empty() && repositoryBaseUri.path[0].empty());
    repositoryBaseUri.path.insert(std::next(repositoryBaseUri.path.begin()), "v2");
    // Effectively, oci://myregistry.com/path/to/repository becomes
    // https://myregistry.com/v2/path/to/repository

    // Update scheme
    repositoryBaseUri.scheme = plainHttp ? "http" : "https";

    // Determine authorization method
    for(auto authFilePath : OciAuthFile::listSearchPaths(authFile.to_string())) {
        try {
            debug("checking %s for OCI registry credentials", authFilePath.string());

            auto authFile = OciAuthFile::readFromFile(authFilePath);
            if(auto auth = authFile.lookupAuth(pathToRepository); auth.has_value()) {
                // TODO: Implement proper authentication flow
                authorization = "Basic ";
                *authorization += *auth;
                debug("found credentials for registry");
                break;
            }
        } catch(std::exception& e) {
            debug("not considering file %s due to errors: %s", authFilePath.string(), e.what());
        }
    }
}

std::string OciStoreConfig::doc()
{
    return
#include "oci-store.md"
        ;
}

ref<Store> OciStoreConfig::openStore() const {
    // TODO: Dependency injection of FileTransfer similar to HTTP store?
    auto fileTransfer = getFileTransfer();
    return make_ref<OciStore>(ref{shared_from_this()}, fileTransfer);
}

std::optional<std::string> OciAuthFile::lookupAuth(
    std::string_view repositoryPath
) const {
    // Simple implementation for finding the entry with the longest prefix.

    std::optional<std::string> result = std::nullopt;
    std::size_t prefixLen = 0;

    for(auto& [prefix, auth] : auths) {
        // A prefix is valid if it either matches the full repository path, or
        // it is a prefix of the repository path up til the end of a segment (i.e., delimted by /).
        bool isValidPrefix = repositoryPath.starts_with(prefix)
            && (repositoryPath.size() == prefix.size() ||
                (prefix.size() != 0 && prefix.back() == '/') ||
                repositoryPath[prefix.size()] == '/');

        if(isValidPrefix && prefix.size() > prefixLen) {
            result = auth;
            prefixLen = prefix.size();
        }
    }

    return result;
}

// TODO: This function can probably simplified using a macro. Not sure if worth it.
std::vector<std::filesystem::path> OciAuthFile::listSearchPaths(
    std::optional<std::filesystem::path> extraPath
) {
    std::vector<std::filesystem::path> paths;

    // Compatibility with podman, buildah, skopeo
    if(auto registryAuthFile = getEnvNonEmpty("REGISTRY_AUTH_FILE"); registryAuthFile.has_value()) {
        try {
            paths.emplace_back(std::move(*registryAuthFile));
        } catch(std::filesystem::filesystem_error& e) {
            warn("not considering $REGISTRY_AUTH_FILE: %s", e.what());
        }
    }

    if(extraPath.has_value()) {
        paths.emplace_back(std::move(*extraPath));
    }

    // Starting here, we use the lookup order described in
    // https://manpages.ubuntu.com/manpages/jammy/man5/containers-auth.json.5.html

#ifdef __linux__
    if(auto xdgRuntimeDir = getEnvNonEmpty("XDG_RUNTIME_DIR"); xdgRuntimeDir.has_value()) {
        try {
            std::filesystem::path path{std::move(*xdgRuntimeDir)};
            path /= "containers";
            path /= "auth.json";
            paths.emplace_back(std::move(path));
        } catch(std::filesystem::filesystem_error& e) {
            debug("failed to construct containers-auth.json for $XDG_RUNTIME_DIR/containers/auth.json: %s", e.what());
        }
    }
#else
    if(auto homeDir = getEnvNonEmpty("HOME"); homeDir.has_value()) {
        try {
            std::filesystem::path path{std::move(*homeDir)};
            path /= ".config";
            path /= "containers";
            path /= "auth.json";
            paths.emplace_back(std::move(path));
        } catch(std::filesystem::filesystem_error& e) {
            debug("failed to construct containers-auth.json for $HOME/.config/containers/auth.json: %s", e.what());
        }
    }
#endif

    if(auto xdgConfigHome = getEnvNonEmpty("XDG_CONFIG_HOME"); xdgConfigHome.has_value()) {
        try {
            std::filesystem::path path{std::move(*xdgConfigHome)};
            path /= "containers";
            path /= "auth.json";
            paths.emplace_back(std::move(path));
        } catch(std::filesystem::filesystem_error& e) {
            debug("failed to construct containers-auth.json for $XDG_CONFIG_HOME/containers/auth.json: %s", e.what());
        }
    }

    if(auto homeDir = getEnvNonEmpty("HOME"); homeDir.has_value()) {
        try {
            std::filesystem::path path{*homeDir};
            path /= ".docker";
            path /= "config.json";
            paths.emplace_back(std::move(path));
        } catch(std::filesystem::filesystem_error& e) {
            debug("failed to construct containers-auth.json for $XDG_CONFIG_HOME/.docker/config.json: %s", e.what());
        }

        try {
            std::filesystem::path path{std::move(*homeDir)};
            path /= ".dockercfg";
            paths.emplace_back(std::move(path));
        } catch(std::filesystem::filesystem_error& e) {
            debug("failed to construct containers-auth.json for $XDG_CONFIG_HOME/.dockercfg: %s", e.what());
        }
    }

    return paths;
}

OciAuthFile OciAuthFile::fromJSON(nlohmann::json const& json) {
    if(json.contains("credHelpers")) {
        debug("key `credHelpers` in containers-auth.json not supported yet by nix");
    }
    if(json.contains("credsStore")) {
        debug("key `credsStore` in containers-auth.json not supported yet by nix");
    }

    if(!json.at("auths").is_object()) {
        debug("bad or missing `auths` key");
        return StringMap{};
    }

    StringMap auths{};
    for(auto it = json["auths"].begin(); it != json["auths"].end(); ++it) {
        std::string prefix = it.key();
        if(!it.value().is_object()) {
            debug("invalid auth object for prefix %s, ignoring", prefix);
            continue;
        }

        if(it.value().size() != 1 || !it.value().contains("auth")) {
            debug("unsupported auth object for prefix %s (only `auth` supported at this point), ignoring", prefix);
            continue;
        }

        auto auth = it.value()["auth"].get<std::string>();
        auths.emplace(std::move(prefix), std::move(auth));
    }
    return auths;
}

OciAuthFile OciAuthFile::readFromFile(std::filesystem::path const& path) {
    std::string body = readFile(path);
    auto json = nlohmann::json::parse(body);
    return OciAuthFile::fromJSON(json);
}

nlohmann::json OciNixManifest::toJSON() const {
    // Construct standards-conform manifest
    nlohmann::json manifestJson;
    manifestJson["schemaVersion"] = 2;
    manifestJson["mediaType"] = mediaTypeOciImageManifest;
    manifestJson["artifactType"] = mediaTypeNixOciManifest;

    nlohmann::json configJson;
    configJson["mediaType"] = mediaTypeNixPathInfo;
    configJson["digest"] = pathInfoHash.to_string(HashFormat::Base16, true);
    configJson["size"] = pathInfoSize;
    manifestJson["config"] = std::move(configJson);

    nlohmann::json narLayerJson;
    narLayerJson["mediaType"] = mediaTypeNixArchive;
    narLayerJson["digest"] = narHash.to_string(HashFormat::Base16, true);
    narLayerJson["size"] = narSize;
    manifestJson["layers"].emplace_back(std::move(narLayerJson));

    return manifestJson;
}

OciNixManifest OciNixManifest::fromJSON(const nlohmann::json &json) {
    if(json.at("mediaType") != mediaTypeOciImageManifest)
        throw OciNixManifestError("unknown `mediaType`");
    if(json.at("artifactType") != mediaTypeNixOciManifest)
        throw OciNixManifestError("unknown `artifactType`");
    if(json.at("config").at("mediaType") != mediaTypeNixPathInfo)
        throw OciNixManifestError("unknown `config.mediaType`, expected %s", mediaTypeNixPathInfo);
    if(!json.at("config").at("digest").is_string())
        throw OciNixManifestError("value for `config.digest` is not a string");
    if(!json.at("config").at("size").is_number_integer())
        throw OciNixManifestError("value for `config.size` is not an integer");
    if(!json.at("layers").is_array())
        throw OciNixManifestError("value for `layers` is not an array");

    // Obtain PathInfo hash
    auto pathInfoHashUnparsed = json.at("config").at("digest").get<std::string_view>();
    // TODO: parseAny() also accepts base64 encoded hashes, which are not OCI compliant
    auto pathInfoHash = Hash::parseAny(pathInfoHashUnparsed, std::nullopt);
    auto pathInfoSize = json.at("config").at("size").get<std::uint64_t>();

    // Obtain NAR hash
    std::optional<std::string_view> narHashUnparsed = std::nullopt;
    std::uint64_t narSize;

    for(auto& layer : json.at("layers")) {
        if(!layer.at("mediaType").is_string())
            continue;
        if(layer["mediaType"].get<std::string_view>() != mediaTypeNixArchive)
            continue;
        if(!layer.at("digest").is_string())
            continue;
        if(!layer.at("size").is_number_unsigned())
            continue;
        narHashUnparsed = layer.at("digest").get<std::string_view>();
        narSize = layer.at("size").get<std::uint64_t>();
        break;
    }
    if(!narHashUnparsed.has_value())
        throw OciNixManifestError("found no layer in `layers` containing a NAR");

    // TODO: Same issue as above
    auto narHash = Hash::parseAny(*narHashUnparsed, std::nullopt);

    return OciNixManifest {
        .pathInfoHash = pathInfoHash,
        .pathInfoSize = pathInfoSize,
        .narHash = narHash,
        .narSize = narSize
    };
}

static RegisterStoreImplementation<OciStore::Config> regOciStore;

OciStore::OciStore(ref<const Config> config, ref<FileTransfer> fileTransfer)
    : Store{*config}
    , config{config}
    , fileTransfer{fileTransfer}
{
    // TODO: Single-POST is not properly implemented yet, so let's enforce the
    //       fallback in the constructor.
    fallbackToPostThenPut.test_and_set();
}

void OciStore::queryPathInfoUncached(const StorePath & path, Callback<std::shared_ptr<const ValidPathInfo>> callback) noexcept {
    auto callbackPtr = std::make_shared<decltype(callback)>(std::move(callback));

    try {
        std::string tag {path.hashPart()};
        downloadManifest(std::move(tag), {[this, callbackPtr, path](std::future<OciNixManifest> fut){
            try {
                auto manifest = fut.get();

                downloadBlobAsPathInfo(
                    manifest.pathInfoHash,
                    {[callbackPtr, path](std::future<UnkeyedValidPathInfo> fut){
                        try {
                            auto pathInfo = fut.get();
                            auto validPathInfo = std::make_shared<ValidPathInfo>(std::move(path), std::move(pathInfo));
                            (*callbackPtr)(std::move(validPathInfo));
                        } catch(FileTransferError& error) {
                            if(error.error == FileTransfer::Error::NotFound) {
                                warn("missing path info blob, treating as not found");
                                (*callbackPtr)(nullptr);
                            } else {
                                callbackPtr->rethrow();
                            }
                        } catch(...) {
                            callbackPtr->rethrow();
                        }
                    }});
            } catch(OciNixManifestError& e) {
                warn("unsupported manifest json, treating as not found: %s", e.what());
                (*callbackPtr)(nullptr);
            } catch(nlohmann::json::exception& e) {
                warn("bad manifest json, treating as not found: %s", e.what());
                (*callbackPtr)(nullptr);
            } catch(FileTransferError& error) {
                if(error.error == FileTransfer::Error::NotFound) {
                    (*callbackPtr)(nullptr);
                } else {
                    callbackPtr->rethrow();
                }
            } catch(...) {
                callbackPtr->rethrow();
            }
        }});
    } catch(...) {
        callbackPtr->rethrow();
    }
}

void OciStore::queryRealisationUncached(const DrvOutput &, Callback<std::shared_ptr<const UnkeyedRealisation>> callback) noexcept {
    try {
        unsupported("queryRealisationUncached");
    } catch(...) {
        callback.rethrow();
    }
}

std::optional<StorePath> OciStore::queryPathFromHashPart(const std::string &hashPart) {
    unsupported("queryPathFromHashPart");
}

ref<const ValidPathInfo> OciStore::addToStoreCommon(
    Source & narSource,
    RepairFlag repair,
    CheckSigsFlag checkSigs,
    fun<ValidPathInfo(HashResult)> mkInfo
) {
    auto fdTemp = createAnonymousTempFile();
    HashSink blobHashSink{HashAlgorithm::SHA256};

    {
        FdSink fileSink(fdTemp.get());
        // TeeSink teeSinkCompressed{fileSink, narHashSink};
        // auto compressionSink = makeCompressionSink(
        //     config.compression, teeSinkCompressed, config.parallelCompression, config.compressionLevel);
        TeeSink teeSinkUncompressed{fileSink, blobHashSink};

        // TODO: Is there an idiomatic way to read narSource into teeSinkUncompressed?
        TeeSource teeSourceUncompressed{narSource, teeSinkUncompressed};
        parseNarListing(teeSourceUncompressed);

        // compressionSink->finish();
        fileSink.flush();
    }

    bool forceUpload = repair == RepairFlag::Repair;

    auto narHashResult = blobHashSink.finish();
    auto info = mkInfo(narHashResult);

    FdSource fileSource(fdTemp.get());

    // Upload NAR and Path Info in parallel
    std::promise<void> narPromise;
    std::promise<std::pair<Hash, std::uint64_t>> pathInfoPromise;

    auto narFuture = narPromise.get_future();
    auto pathInfoFuture = pathInfoPromise.get_future();

    uploadBlob(
        std::move(narHashResult.hash),
        fileSource,
        narHashResult.numBytesDigested,
        forceUpload,
        {[narPromise = std::move(narPromise)](std::future<std::optional<FileTransferResult>> fut) mutable {
            try {
                (void)fut.get();
                narPromise.set_value();
            } catch(...) {
                narPromise.set_exception(std::current_exception());
            }
        }});
    uploadPathInfoBlob(
        HashAlgorithm::SHA256,
        info,
        forceUpload,
        {[pathInfoPromise = std::move(pathInfoPromise)](std::future<std::pair<Hash, std::uint64_t>> fut) mutable {
            try {
                auto [hash, size] = fut.get();
                pathInfoPromise.set_value({hash, size});
            } catch(...) {
                pathInfoPromise.set_exception(std::current_exception());
            }
        }});

    narFuture.get();
    auto [pathInfoHash, pathInfoSize] = pathInfoFuture.get();

    // Use path hash as tag for lookup
    // TODO: Clarify if this design is sound or if the -<name> part MUST be included as well.
    static_assert(decltype(info.path)::HashLen <= 128,
        "Nix base32 hashes when used as OCI tags must be at most 128 characters");
    auto tag = std::string{info.path.hashPart()};

    auto manifest = OciNixManifest {
        .pathInfoHash = std::move(pathInfoHash),
        .pathInfoSize = pathInfoSize,
        .narHash = info.narHash,
        .narSize = info.narSize,
    };

    std::promise<void> manifestPromise;
    uploadManifest(
        std::move(tag),
        std::move(manifest),
        {[&](std::future<Hash> fut){
            try {
                (void)fut.get();
                manifestPromise.set_value();
            } catch(...) {
                manifestPromise.set_exception(std::current_exception());
            }
        }}
    );

    manifestPromise.get_future().get();

    return make_ref<const ValidPathInfo>(info);
}

void OciStore::addToStore(
    const ValidPathInfo& info,
    Source& narSource,
    RepairFlag repair,
    CheckSigsFlag checkSigs
) {
    addToStoreCommon(narSource, repair, checkSigs, [info](auto narHash){
        return info;
    });
}

// Code adapted from BinaryCacheStore::addToStoreFromDump()
StorePath OciStore::addToStoreFromDump(
    Source &dump, std::string_view name,
    FileSerialisationMethod dumpMethod,
    ContentAddressMethod hashMethod,
    HashAlgorithm hashAlgo,
    const StorePathSet &references,
    RepairFlag repair
) {
    std::optional<Hash> caHash;
    std::string nar;

    // Calculating Git hash from NAR stream not yet implemented. May not
    // be possible to implement in single-pass if the NAR is in an
    // inconvenient order. Could fetch after uploading, however.
    if (hashMethod.getFileIngestionMethod() == FileIngestionMethod::Git)
        unsupported("addToStoreFromDump");

    if (auto * dump2p = dynamic_cast<StringSource *>(&dump)) {
        auto & dump2 = *dump2p;
        // Hack, this gives us a "replayable" source so we can compute
        // multiple hashes more easily.
        //
        // Only calculate if the dump is in the right format, however.
        if (static_cast<FileIngestionMethod>(dumpMethod) == hashMethod.getFileIngestionMethod())
            caHash = hashString(HashAlgorithm::SHA256, dump2.s);
        switch (dumpMethod) {
        case FileSerialisationMethod::NixArchive:
            // The dump is already NAR in this case, just use it.
            nar = dump2.s;
            break;
        case FileSerialisationMethod::Flat: {
            // The dump is Flat, so we need to convert it to NAR with a
            // single file.
            StringSink s;
            dumpString(dump2.s, s);
            nar = std::move(s.s);
            break;
        }
        }
    } else {
        // Otherwise, we have to do th same hashing as NAR so our single
        // hash will suffice for both purposes.
        if (dumpMethod != FileSerialisationMethod::NixArchive || hashAlgo != HashAlgorithm::SHA256)
            unsupported("addToStoreFromDump");
    }
    StringSource narDump{nar};

    // Use `narDump` if we wrote to `nar`.
    Source & narDump2 = nar.size() > 0 ? static_cast<Source &>(narDump) : dump;

    return addToStoreCommon(
               narDump2,
               repair,
               CheckSigs,
               [&](HashResult nar) {
                   auto info = ValidPathInfo::makeFromCA(
                       *this,
                       name,
                       ContentAddressWithReferences::fromParts(
                           hashMethod,
                           caHash ? *caHash : nar.hash,
                           {
                               .others = references,
                               // caller is not capable of creating a self-reference, because this is content-addressed
                               // without modulus
                               .self = false,
                           }),
                       nar.hash);
                   info.narSize = nar.numBytesDigested;
                   return info;
               })
        ->path;
}

void OciStore::registerDrvOutputUnchecked(const Realisation &output) {
    unsupported("registerDrvOutputUnchecked");
}

ref<RemoteFSAccessor> OciStore::getRemoteFSAccessor(bool requireValidPath)
{
    return make_ref<RemoteFSAccessor>(ref<Store>(shared_from_this()), requireValidPath, config->localNarCache);
}

void OciStore::narFromPath(const StorePath &path, Sink &sink) {
    // TODO: We should already know the blob digest of the NAR here, right?
    //       --> No need to lookup the manifest again

    // 1. Download manifest
    std::promise<OciNixManifest> promiseManifest;
    std::string tag {path.hashPart()};
    downloadManifest(std::move(tag), {[&promiseManifest](std::future<OciNixManifest> fut){
        try {
            promiseManifest.set_value(fut.get());
        } catch(...) {
            promiseManifest.set_exception(std::current_exception());
        }
    }});
    auto manifest = promiseManifest.get_future().get();

    // 2. Download blob associated with NAR
    downloadBlob(manifest.narHash, sink);
}

ref<SourceAccessor> OciStore::getFSAccessor(bool requireValidPath)
{
    return getRemoteFSAccessor(requireValidPath);
}

std::shared_ptr<SourceAccessor> OciStore::getFSAccessor(const StorePath & storePath, bool requireValidPath)
{
    return getRemoteFSAccessor(requireValidPath)->accessObject(storePath);
}

std::optional<TrustedFlag> OciStore::isTrustedClient() {
    return std::nullopt;
}

void OciStore::downloadManifest(
    std::string tag,
    Callback<OciNixManifest> callback
) noexcept {
    auto callbackPtr = std::make_shared<decltype(callback)>(std::move(callback));

    try {
        ParsedURL manifestUrl = config->repositoryBaseUri;
        manifestUrl.path.emplace_back("manifests");
        manifestUrl.path.emplace_back(std::move(tag));

        FileTransferRequest request{std::move(manifestUrl)};
        if(config->authorization.has_value())
            request.headers.emplace_back("Authorization", *config->authorization);
        request.headers.emplace_back("Accept", OciNixManifest::mediaTypeOciImageManifest);

        fileTransfer->enqueueFileTransfer(std::move(request), {[callbackPtr](std::future<FileTransferResult> fut){
            try {
                auto res = fut.get();
                auto json = nlohmann::json::parse(res.data);
                auto manifest = OciNixManifest::fromJSON(json);
                (*callbackPtr)(std::move(manifest));
            } catch(...) {
                callbackPtr->rethrow();
            }
        }});
    } catch(...) {
        callbackPtr->rethrow();
    }
}

void OciStore::downloadBlob(
    Hash const& hash,
    Sink& sink
) {
    HashSink hashSink{hash.algo};
    TeeSink teeSink{sink, hashSink};

    ParsedURL blobUrl = config->repositoryBaseUri;
    blobUrl.path.emplace_back("blobs");
    blobUrl.path.emplace_back(hash.to_string(HashFormat::Base16, true));

    FileTransferRequest request(std::move(blobUrl));
    if(config->authorization.has_value())
        request.headers.emplace_back("Authorization", *config->authorization);

    fileTransfer->download(std::move(request), teeSink);

    if(hashSink.finish().hash != hash)
        throw OciStoreError("downloaded blob hash mismatch");
}

void OciStore::downloadBlobAsPathInfo(
    Hash const& hash,
    Callback<UnkeyedValidPathInfo> callback
) noexcept {
    auto callbackPtr = std::make_shared<decltype(callback)>(std::move(callback));

    try {
        ParsedURL blobUrl = config->repositoryBaseUri;
        blobUrl.path.emplace_back("blobs");
        blobUrl.path.emplace_back(hash.to_string(HashFormat::Base16, true));

        FileTransferRequest request(std::move(blobUrl));
        if(config->authorization.has_value())
            request.headers.emplace_back("Authorization", *config->authorization);

        fileTransfer->enqueueFileTransfer(
            request,
            {[hash, callbackPtr](std::future<FileTransferResult> fut) mutable {
                try {
                    auto result = fut.get();

                    // TODO: Is it possible to constraint the maximum size to prevent the server from sending too much data?
                    if(hashString(hash.algo, result.data) != hash)
                        throw OciStoreError("downloaded blob hash mismatch");

                    auto json = nlohmann::json::parse(result.data);
                    auto pathInfo = UnkeyedValidPathInfo::fromJSON(nullptr, json);
                    (*callbackPtr)(std::move(pathInfo));
                } catch(...) {
                    callbackPtr->rethrow();
                }
            }});
    } catch(...) {
        callbackPtr->rethrow();
    }
}

void OciStore::uploadBlob(
    Hash const& hash,
    RestartableSource& source,
    std::uint64_t sizeHint,
    bool force,
    Callback<std::optional<FileTransferResult>> callback
) noexcept {
    if(force) {
        uploadBlobAutoMethod(hash, source, sizeHint, {[callback = std::move(callback)](std::future<FileTransferResult> fut) mutable {
            try {
                auto result = fut.get();
                callback(result);
            } catch(...) {
                callback.rethrow();
            }
        }});
    } else {
        checkBlobExists(hash, {[this, hash, &source, sizeHint, callback = std::move(callback)](std::future<bool> fut) mutable {
            try {
                auto exists = fut.get();
                if(exists) {
                    debug("blob %s already exists, not uploading", hash.to_string(HashFormat::Base16, true));
                    callback(std::nullopt);
                    return;
                }
            } catch(...) {
                callback.rethrow();
                return;
            }

            uploadBlobAutoMethod(
                hash,
                source,
                sizeHint,
                {[callback = std::move(callback)](std::future<FileTransferResult> fut) mutable {
                    try {
                        auto result = fut.get();
                        callback(result);
                    } catch(...) {
                        callback.rethrow();
                    }
                }}
            );
        }});
    }
}

void OciStore::uploadPathInfoBlob(
    HashAlgorithm algo,
    UnkeyedValidPathInfo const& pathInfo,
    bool force,
    Callback<std::pair<Hash, std::uint64_t>> callback
) noexcept {
    auto callbackPtr = std::make_shared<decltype(callback)>(std::move(callback));

    try {
        auto json = pathInfo.toJSON(nullptr, true, PathInfoJsonFormat::V2);
        auto blob = std::make_shared<std::string>(json.dump());
        auto hash = hashString(algo, std::string_view{*blob});
        auto source = std::make_shared<StringSource>(*blob);

        uploadBlob(
            hash, *source, blob->size(), force,
            {[callbackPtr, blob, hash, source](std::future<std::optional<FileTransferResult>> fut) mutable {
                try {
                    (void)fut.get();
                    (*callbackPtr)({std::move(hash), blob->size()});
                } catch(...) {
                    callbackPtr->rethrow();
                }
            }}
        );
    } catch(...) {
        callbackPtr->rethrow();
    }
}

void OciStore::checkBlobExists(Hash const& hash, Callback<bool> callback) noexcept {
    auto callbackPtr = std::make_shared<decltype(callback)>(std::move(callback));

    try {
        ParsedURL blobUrl = config->repositoryBaseUri;
        blobUrl.path.emplace_back("blobs");
        blobUrl.path.emplace_back(hash.to_string(HashFormat::Base16, true));

        FileTransferRequest request(blobUrl);
        if(config->authorization.has_value())
            request.headers.emplace_back("Authorization", *config->authorization);
        // Perform HEAD to check if blob is already present in repository without downloading it
        request.method = HttpMethod::Head;

        fileTransfer->enqueueFileTransfer(std::move(request), {[callbackPtr](std::future<FileTransferResult> fut) {
            try {
                (void)fut.get();
                (*callbackPtr)(true);
            } catch(FileTransferError& error) {
                if(error.error == FileTransfer::Error::NotFound) {
                    (*callbackPtr)(false);
                } else {
                    (*callbackPtr).rethrow();
                }
            } catch(...) {
                (*callbackPtr).rethrow();
            }
        }});
    } catch(...) {
        callbackPtr->rethrow();
    }
}

void OciStore::uploadBlobAutoMethod(
    Hash const& hash,
    RestartableSource& source,
    std::uint64_t sizeHint,
    Callback<FileTransferResult> callback
) noexcept {
    bool trySinglePostMethod = !fallbackToPostThenPut.test(std::memory_order_relaxed);

    if(!trySinglePostMethod) {
        uploadBlobPostThenPut(hash, source, sizeHint, std::move(callback));
        return;
    }

    uploadBlobSinglePost(
        hash,
        source,
        sizeHint,
        {[this, callback = std::move(callback), hash, &source, sizeHint](std::future<FileTransferResult> fut) mutable {
            try {
                callback(fut.get());
            } catch(FileTransferError& e) {
                if(e.error == FileTransfer::Misc) {
                    // misc error (incl. bad request)
                    // let's fall back to "POST then PUT" method
                    bool alreadySet = fallbackToPostThenPut.test_and_set(std::memory_order_relaxed);
                    if(!alreadySet)
                        warn("oci 'Single POST' upload method failed, falling back to 'POST then PUT' method");

                    uploadBlobPostThenPut(
                        hash,
                        source,
                        sizeHint,
                        {[callback = std::move(callback)](std::future<FileTransferResult> fut) mutable {
                            try {
                                callback(fut.get());
                            } catch(...) {
                                callback.rethrow();
                            }
                        }}
                    );
                } else {
                    callback.rethrow();
                }
            } catch(...) {
                callback.rethrow();
            }
        }}
    );
}

void OciStore::uploadBlobPostThenPut(
    Hash const& hash,
    RestartableSource& source,
    std::uint64_t sizeHint,
    Callback<FileTransferResult> callback
) noexcept {
    determineBlobUploadLocation(hash, {[this, callback = std::move(callback), &source, sizeHint](std::future<ParsedURL> fut) mutable {
        auto callbackPtr = std::make_shared<decltype(callback)>(std::move(callback));

        try {
            auto uploadLocation = fut.get();
            // TODO: uploadBlobToLocation might fail but before we retry, we
            //       should actually be grabbing a new location.
            //       Clarify if we can have such two-stage file transfer which
            //       starts from the beginning when retrying.
            uploadBlobToLocation(
                std::move(uploadLocation),
                source,
                sizeHint,
                {[callbackPtr](std::future<FileTransferResult> fut) mutable {
                    try {
                        (*callbackPtr)(fut.get());
                    } catch(...) {
                        callbackPtr->rethrow();
                    }
                }}
            );
        } catch(...) {
            callbackPtr->rethrow();
        }
    }});
}

void OciStore::determineBlobUploadLocation(
    Hash const& hash,
    Callback<ParsedURL> callback
) noexcept {
    auto callbackPtr = std::make_shared<decltype(callback)>(std::move(callback));

    try {
        auto hashHex = hash.to_string(HashFormat::Base16, true);

        ParsedURL url = config->repositoryBaseUri;
        url.path.emplace_back("blobs");
        url.path.emplace_back("uploads");
        url.path.emplace_back(""); // we need a trailing slash

        FileTransferRequest request(url);
        if(config->authorization.has_value())
            request.headers.emplace_back("Authorization", *config->authorization);
        request.method = HttpMethod::Post;
        // Place dummy upload data to work around assertion that checks for presence of data for POST method.
        auto nullSource = std::make_shared<StringSource>(std::string_view{""});
        request.data = FileTransferRequest::UploadData(0, *nullSource);

        fileTransfer->enqueueFileTransfer(
            std::move(request),
            {[callbackPtr, nullSource, sessionUrl = std::move(url), hashHex](std::future<FileTransferResult> fut) {
                try {
                    auto result = fut.get();

                    if(!result.location.has_value())
                        throw Error("registry did not provide a location to upload the blob to");

                    auto finalUrl = parseURLRelative(*result.location, sessionUrl);
                    finalUrl.query.emplace("digest", std::move(hashHex));
                    (*callbackPtr)(std::move(finalUrl));
                } catch(...) {
                    callbackPtr->rethrow();
                }
            }}
        );
    } catch(...) {
        callbackPtr->rethrow();
    }
}

void OciStore::uploadBlobToLocation(
    ParsedURL uploadLocation,
    RestartableSource& source,
    std::uint64_t sizeHint,
    Callback<FileTransferResult> callback
) noexcept {
    auto callbackPtr = std::make_shared<decltype(callback)>(std::move(callback));

    try {
        FileTransferRequest request(uploadLocation);

        // TODO: We are forwarding credentials to potentially arbitrary upload locations here
        //       Need to investigate how official clients do it (origin check?)
        if(config->authorization.has_value())
            request.headers.emplace_back("Authorization", *config->authorization);
        request.method = HttpMethod::Put;
        request.mimeType = "application/octet-stream";
        request.data = FileTransferRequest::UploadData(sizeHint, source);

        fileTransfer->enqueueFileTransfer(std::move(request), {[callbackPtr](std::future<FileTransferResult> fut) {
            try {
                auto result = fut.get();
                (*callbackPtr)(std::move(result));
            } catch(...) {
                (*callbackPtr).rethrow();
            }
        }});
    } catch(...) {
        callbackPtr->rethrow();
    }
}

void OciStore::uploadBlobSinglePost(
    Hash const& hash,
    RestartableSource& source,
    std::uint64_t sizeHint,
    Callback<FileTransferResult> callback
) noexcept {
    auto callbackPtr = std::make_shared<decltype(callback)>(std::move(callback));

    try {
        auto hashHex = hash.to_string(HashFormat::Base16, true);

        ParsedURL url = config->repositoryBaseUri;
        url.path.emplace_back("blobs");
        url.path.emplace_back("uploads");
        url.path.emplace_back(""); // we need a trailing slash
        url.query.emplace("digest", hashHex);

        FileTransferRequest request(url);
        if(config->authorization.has_value())
            request.headers.emplace_back("Authorization", *config->authorization);
        request.method = HttpMethod::Post;
        request.mimeType = "application/octet-stream";
        request.data = FileTransferRequest::UploadData(sizeHint, source);

        fileTransfer->enqueueFileTransfer(std::move(request), {[callbackPtr](std::future<FileTransferResult> fut) {
            try {
                // TODO: We need to handle HTTP 202 Accepted here.
                //       A 202 status indicates that the registry does not
                //       support Single-POST upload.
                auto result = fut.get();
                (*callbackPtr)(std::move(result));
            } catch(...) {
                (*callbackPtr).rethrow();
            }
        }});
    } catch(...) {
        callbackPtr->rethrow();
    }
}

void OciStore::uploadManifest(
    std::string tag,
    OciNixManifest const& manifest,
    Callback<Hash> callback
) noexcept {
    auto callbackPtr = std::make_shared<decltype(callback)>(std::move(callback));

    try {
        auto manifestString = std::make_shared<std::string>(manifest.toJSON().dump());
        auto source = std::make_shared<StringSource>(*manifestString);

        ParsedURL url = config->repositoryBaseUri;
        url.path.emplace_back("manifests");
        url.path.emplace_back(std::move(tag));

        FileTransferRequest request(std::move(url));
        request.method = HttpMethod::Put;
        request.headers.emplace_back("Content-Type", OciNixManifest::mediaTypeOciImageManifest);
        if(config->authorization.has_value())
            request.headers.emplace_back("Authorization", *config->authorization);
        request.data = FileTransferRequest::UploadData(manifestString->size(), *source);

        fileTransfer->enqueueFileTransfer(std::move(request), {[callbackPtr, manifestString, source](std::future<FileTransferResult> fut){
            try {
                (void)fut.get();

                Hash hash = hashString(
                    HashAlgorithm::SHA256,
                    std::string_view{*manifestString}
                );
                (*callbackPtr)(std::move(hash));
            } catch(...) {
                callbackPtr->rethrow();
            }
        }});
    } catch(...) {
        callbackPtr->rethrow();
    }
}

} // namespace nix
