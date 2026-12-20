#include "nix/util/signals.hh"
#include "nix/cmd/command.hh"
#include "nix/main/shared.hh"
#include "nix/store/store-open.hh"
#include "nix/util/thread-pool.hh"
#include "nix/store/filetransfer.hh"

#include <atomic>

namespace nix {

struct CmdCopySigs : StorePathsCommand
{
    std::vector<StoreReference> substituterUris;

    CmdCopySigs()
    {
        addFlag({
            .longName = "substituter",
            .shortName = 's',
            .description = "Copy signatures from the specified store.",
            .labels = {"store-uri"},
            .handler = {[&](std::string s) { substituterUris.push_back(StoreReference::parse(s)); }},
        });
    }

    std::string description() override
    {
        return "copy store path signatures from substituters";
    }

    std::string doc() override
    {
        return
#include "store-copy-sigs.md"
            ;
    }

    void run(ref<Store> store, StorePaths && storePaths) override
    {
        if (substituterUris.empty())
            throw UsageError("you must specify at least one substituter using '-s'");

        // FIXME: factor out commonality with MixVerify.
        std::vector<ref<Store>> substituters;
        for (auto & s : substituterUris)
            substituters.push_back(openStore(StoreReference{s}));

        ThreadPool pool{fileTransferSettings.httpConnections};

        std::atomic<size_t> added{0};

        // logger->setExpected(doneLabel, storePaths.size());

        auto doPath = [&](const StorePath & storePath) {
            // Activity act(*logger, lvlInfo, "getting signatures for '%s'", storePath);

            checkInterrupt();

            auto info = store->queryPathInfo(storePath);

            Signatures newSigs;

            for (auto & store2 : substituters) {
                try {
                    auto info2 = store2->queryPathInfo(info->path);

                    /* Don't import signatures that don't match this
                       binary. */
                    if (info->narHash != info2->narHash || info->narSize != info2->narSize
                        || info->references != info2->references)
                        continue;

                    for (const auto & [keyId, sig] : info2->sigs.entries())
                        if (!info->sigs.contains(keyId, sig))
                            newSigs.insert(keyId, sig);
                } catch (InvalidPath &) {
                } catch (Error & e) {
                    e.addTrace(
                        {},
                        "while getting the signatures of path '%s' from '%s'",
                        store->printStorePath(storePath),
                        store2->config.getHumanReadableURI());
                    throw;
                }
            }

            if (!newSigs.empty()) {
                store->addSignatures(storePath, newSigs);
                added += newSigs.total_size();
            }

            // logger->incProgress(doneLabel);
        };

        for (auto & storePath : storePaths)
            pool.enqueue(std::bind(doPath, storePath));

        pool.process();

        printInfo("imported %d signatures", added);
    }
};

static auto rCmdCopySigs = registerCommand2<CmdCopySigs>({"store", "copy-sigs"});

struct CmdSign : StorePathsCommand
{
    std::filesystem::path secretKeyFile;

    CmdSign()
    {
        addFlag({
            .longName = "key-file",
            .shortName = 'k',
            .description = "File containing the secret signing key.",
            .labels = {"file"},
            .handler = {&secretKeyFile},
            .completer = completePath,
            .required = true,
        });
    }

    std::string description() override
    {
        return "sign store paths with a local key";
    }

    void run(ref<Store> store, StorePaths && storePaths) override
    {
        auto [keyId, signer] = named_secret_key::parse(readFile(secretKeyFile));

        size_t added{0};

        for (auto & storePath : storePaths) {
            auto info = store->queryPathInfo(storePath);

            auto sig = signer->signDetached(info->fingerprint(*store));

            if (!info->sigs.contains(keyId, sig)) {
                store->addSignatures(storePath, {{keyId, sig}});
                added++;
            }
        }

        printInfo("added %d signatures", added);
    }
};

static auto rCmdSign = registerCommand2<CmdSign>({"store", "sign"});

struct CmdKeyGenerateSecret : Command
{
    std::optional<std::string> keyName;
    std::string keyType = "ed25519";

    CmdKeyGenerateSecret()
    {
        addFlag({
            .longName = "key-name",
            .description = "Identifier of the key (e.g. `cache.example.org-1`).",
            .labels = {"name"},
            .handler = {&keyName},
        });

        addFlag({
            .longName = "key-type",
            .description = fmt("Type of key: one of %s.", concatStringsSep(", ", crypto::key_type::getAll())),
            .labels = {"type"},
            .handler = {&keyType},
        });
    }

    std::string description() override
    {
        return "generate a secret key for signing store paths";
    }

    std::string doc() override
    {
        return
#include "key-generate-secret.md"
            ;
    }

    void run() override
    {
        using namespace nix::crypto;

        logger->stop();
        auto secretKey = SecretKey::generate(key_type::parse(keyType));
        auto publicKey = secretKey->getPublicKey();
        auto keyId = keyName ? KeyId{*keyName} : KeyId::hashOf(*publicKey);
        keyId.check(*publicKey);
        writeFull(getStandardOutput(), named_secret_key::render(keyId, *secretKey));
    }
};

struct CmdKeyConvertSecretToPublic : Command
{
    std::string description() override
    {
        return "generate a public key for verifying store paths from a secret key read from standard input";
    }

    std::string doc() override
    {
        return
#include "key-convert-secret-to-public.md"
            ;
    }

    void run() override
    {
        auto [keyId, signer] = named_secret_key::parse(drainFD(STDIN_FILENO));
        logger->stop();
        writeFull(getStandardOutput(), named_public_key::render(keyId, *signer->getPublicKey()));
    }
};

struct CmdKey : NixMultiCommand
{
    CmdKey()
        : NixMultiCommand(
              "key",
              {
                  {"generate-secret", []() { return make_ref<CmdKeyGenerateSecret>(); }},
                  {"convert-secret-to-public", []() { return make_ref<CmdKeyConvertSecretToPublic>(); }},
              })
    {
    }

    std::string description() override
    {
        return "generate and convert Nix signing keys";
    }

    Category category() override
    {
        return catUtility;
    }
};

static auto rCmdKey = registerCommand<CmdKey>("key");

} // namespace nix
