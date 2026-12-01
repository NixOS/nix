#include "nix/fetchers/git-lfs-fetch.hh"
#include "nix/fetchers/git-utils.hh"
#include "nix/util/deleter.hh"
#include "nix/util/file-system.hh"
#include "nix/util/url.hh"

#include <git2/blob.h>
#include <git2/commit.h>
#include <git2/config.h>
#include <git2/global.h>
#include <git2/remote.h>
#include <git2/repository.h>
#include <git2/signature.h>
#include <git2/tree.h>
#include <gtest/gtest.h>

namespace nix::lfs {

struct GitLFSParameterizedTestFixture : public ::testing::TestWithParam<std::pair<std::string, std::string>>
{};

TEST_P(GitLFSParameterizedTestFixture, get_lfs_api)
{
    auto & [input, expected] = GetParam();
    ASSERT_EQ(getLfsApi(parseURL(input)).endpoint, expected);
};

INSTANTIATE_TEST_SUITE_P(
    GitLFSTests,
    GitLFSParameterizedTestFixture,
    ::testing::Values(
        std::pair{"https://git-server.com/foo/bar", "https://git-server.com/foo/bar.git/info/lfs"},
        std::pair{"https://git-server.com/foo/bar.git", "https://git-server.com/foo/bar.git/info/lfs"},
        std::pair{"https://git-server.com", "https://git-server.com/.git/info/lfs"},
        std::pair{"https://git-server.com/", "https://git-server.com/.git/info/lfs"},
        std::pair{"https://git-server.com//", "https://git-server.com//.git/info/lfs"},
        std::pair{"https://git-server.com/foo/bar/", "https://git-server.com/foo/bar.git/info/lfs"}));

class GitLFSEndpointTest : public ::testing::Test
{
    std::unique_ptr<AutoDelete> delTmpDir;

protected:
    using GitRepoHandle = std::unique_ptr<git_repository, Deleter<git_repository_free>>;
    using GitConfigHandle = std::unique_ptr<git_config, Deleter<git_config_free>>;
    using GitConfigEntryHandle = std::unique_ptr<git_config_entry, Deleter<git_config_entry_free>>;
    using GitRemoteHandle = std::unique_ptr<git_remote, Deleter<git_remote_free>>;

    std::filesystem::path tmpDir;
    GitRepoHandle repo;

    void SetUp() override
    {
        ASSERT_GE(git_libgit2_init(), 0);
        tmpDir = createTempDir();
        delTmpDir = std::make_unique<AutoDelete>(tmpDir, /*recursive=*/true);
        ASSERT_EQ(git_repository_init(Setter(repo), tmpDir.string().c_str(), /*is_bare=*/1), 0);

        GitRemoteHandle remote;
        ASSERT_EQ(git_remote_create(Setter(remote), repo.get(), "origin", "https://origin.example.com/repo.git"), 0);
    }

    void TearDown() override
    {
        repo.reset();
        delTmpDir.reset();
    }

    void setConfig(const char * name, const char * value)
    {
        GitConfigHandle config;
        ASSERT_EQ(git_repository_config(Setter(config), repo.get()), 0);
        ASSERT_EQ(git_config_set_string(config.get(), name, value), 0);
    }

    git_oid commitLfsConfig(std::string_view content)
    {
        git_oid blob, tree, commit;
        EXPECT_EQ(git_blob_create_from_buffer(&blob, repo.get(), content.data(), content.size()), 0);

        std::unique_ptr<git_treebuilder, Deleter<git_treebuilder_free>> builder;
        EXPECT_EQ(git_treebuilder_new(Setter(builder), repo.get(), nullptr), 0);
        EXPECT_EQ(git_treebuilder_insert(nullptr, builder.get(), ".lfsconfig", &blob, GIT_FILEMODE_BLOB), 0);
        EXPECT_EQ(git_treebuilder_write(&tree, builder.get()), 0);

        std::unique_ptr<git_tree, Deleter<git_tree_free>> treeObj;
        EXPECT_EQ(git_tree_lookup(Setter(treeObj), repo.get(), &tree), 0);
        std::unique_ptr<git_signature, Deleter<git_signature_free>> sig;
        EXPECT_EQ(git_signature_now(Setter(sig), "nix", "nix@example.com"), 0);
        EXPECT_EQ(
            git_commit_create_v(
                &commit, repo.get(), nullptr, sig.get(), sig.get(), nullptr, "lfsconfig", treeObj.get(), 0),
            0);
        return commit;
    }
};

TEST_F(GitLFSEndpointTest, uses_lfsconfig_url)
{
    auto rev = commitLfsConfig("[lfs]\n\turl = https://lfs.example.com/lfsconfig\n");

    Fetch fetch(repo.get(), rev);
    EXPECT_EQ(fetch.url.to_string(), "https://lfs.example.com/lfsconfig");
}

TEST_F(GitLFSEndpointTest, explicit_lfs_url_overrides_lfsconfig)
{
    setConfig("lfs.url", "https://lfs.example.com/custom");
    auto rev = commitLfsConfig("[lfs]\n\turl = https://lfs.example.com/lfsconfig\n");

    Fetch fetch(repo.get(), rev);
    EXPECT_EQ(fetch.url.to_string(), "https://lfs.example.com/custom");
}

TEST_F(GitLFSEndpointTest, lfsconfig_without_url_falls_back_to_origin_remote)
{
    auto rev = commitLfsConfig("[lfs]\n\tconcurrenttransfers = 4\n");

    Fetch fetch(repo.get(), rev);
    EXPECT_EQ(fetch.url.to_string(), "https://origin.example.com/repo.git");
}

TEST_F(GitLFSEndpointTest, invalid_lfsconfig_falls_back_to_origin_remote)
{
    auto rev = commitLfsConfig("[lfs\n\turl = https://lfs.example.com/lfsconfig\n");

    Fetch fetch(repo.get(), rev);
    EXPECT_EQ(fetch.url.to_string(), "https://origin.example.com/repo.git");
}

TEST_F(GitLFSEndpointTest, uses_remote_lfsurl)
{
    setConfig("remote.origin.lfsurl", "https://lfs.example.com/remote");

    Fetch fetch(repo.get(), git_oid{});
    EXPECT_EQ(fetch.url.to_string(), "https://lfs.example.com/remote");
}

TEST_F(GitLFSEndpointTest, uses_lfsconfig_remote_lfsurl)
{
    auto rev = commitLfsConfig("[remote \"origin\"]\n\tlfsurl = https://lfs.example.com/lfsconfig-remote\n");

    Fetch fetch(repo.get(), rev);
    EXPECT_EQ(fetch.url.to_string(), "https://lfs.example.com/lfsconfig-remote");
}

TEST_F(GitLFSEndpointTest, lfsconfig_lfs_url_overrides_remote_lfsurl)
{
    setConfig("remote.origin.lfsurl", "https://lfs.example.com/remote");
    auto rev = commitLfsConfig("[lfs]\n\turl = https://lfs.example.com/lfsconfig\n");

    Fetch fetch(repo.get(), rev);
    EXPECT_EQ(fetch.url.to_string(), "https://lfs.example.com/lfsconfig");
}

TEST_F(GitLFSEndpointTest, uses_explicit_lfs_url)
{
    setConfig("lfs.url", "https://lfs.example.com/custom");

    Fetch fetch(repo.get(), git_oid{});
    EXPECT_EQ(fetch.url.to_string(), "https://lfs.example.com/custom");
}

TEST_F(GitLFSEndpointTest, falls_back_to_origin_remote)
{
    Fetch fetch(repo.get(), git_oid{});
    EXPECT_EQ(fetch.url.to_string(), "https://origin.example.com/repo.git");
}

TEST_F(GitLFSEndpointTest, empty_lfs_url_falls_back_to_origin_remote)
{
    setConfig("lfs.url", "");

    Fetch fetch(repo.get(), git_oid{});
    EXPECT_EQ(fetch.url.to_string(), "https://origin.example.com/repo.git");
}

TEST_F(GitLFSEndpointTest, valueless_lfs_url_falls_back_to_origin_remote)
{
    auto configPath = tmpDir / "config";
    writeFile(configPath, readFile(configPath) + "\n[lfs]\n\turl\n");

    // Reopen repository so libgit2 sees the updated config file on disk.
    repo.reset();
    ASSERT_EQ(git_repository_open(Setter(repo), tmpDir.string().c_str()), 0);

    // Verify libgit2 actually returns a null value for a valueless config key.
    GitConfigHandle config;
    ASSERT_EQ(git_repository_config(Setter(config), repo.get()), 0);
    GitConfigEntryHandle entry;
    ASSERT_EQ(git_config_get_entry(Setter(entry), config.get(), "lfs.url"), 0);
    ASSERT_EQ(entry->value, nullptr);

    Fetch fetch(repo.get(), git_oid{});
    EXPECT_EQ(fetch.url.to_string(), "https://origin.example.com/repo.git");
}

} // namespace nix::lfs
