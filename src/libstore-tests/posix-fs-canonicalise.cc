#include <gtest/gtest.h>

#include "nix/store/globals.hh"
#include "nix/store/local-settings.hh"
#include "nix/store/posix-fs-canonicalise.hh"
#include "nix/util/file-system.hh"
#include "nix/util/fs-sink.hh"
#include "nix/util/result.hh"
#include "nix/util/system-error.hh"

#if NIX_SUPPORT_ACL
#  include <sys/xattr.h>

#  include <atomic>
#  include <thread>
#endif

namespace nix {

#if NIX_SUPPORT_ACL

class CanonicaliseXAttrsTest : public ::testing::Test
{
protected:
    AutoDelete tmpDir;
    std::filesystem::path file;

    /**
     * Starts out as the default `ignored-acls`, which keep attributes
     * that the system may put on every file, like `security.selinux`.
     */
    StringSet ignoredAcls = settings.getLocalSettings().ignoredAcls.get();

    void SetUp() override
    {
        tmpDir = AutoDelete(createTempDir());
        file = tmpDir.path() / "file";
        writeFile(file, "");
        /* Builds on Linux make the xattr syscalls fail with ENOTSUP (see
           `filter-syscalls`), so these tests only run outside of them. */
        if (setXAttr("user.test") == -1) {
            if (errno == ENOTSUP)
                GTEST_SKIP() << "extended attributes are not supported here, e.g. inside a Nix build";
            throw SysError("setting an extended attribute on %s", PathFmt(file));
        }
        ASSERT_TRUE(hasXAttr("user.test"));
    }

    /**
     * Some systems don't store attributes with empty values, so give
     * them one.
     */
    int setXAttr(const char * name)
    {
        return ::setxattr(file.c_str(), name, "1", 1, 0);
    }

    bool hasXAttr(const char * name)
    {
        return ::getxattr(file.c_str(), name, nullptr, 0) != -1;
    }

    /**
     * Canonicalise `file` many times, both by path and through a file
     * descriptor like when restoring a store object, while another thread
     * keeps adding and removing the attribute `name`, like a process that
     * tags files behind our back. The races this is after are only
     * likely with at least two CPUs.
     */
    void canonicaliseWhileToggling(const char * name)
    {
        /* Ignored, so it must survive every canonicalisation. */
        ignoredAcls.insert("user.test");

        std::atomic<unsigned int> added = 0;
        std::jthread toggler([&](std::stop_token stop) {
            while (!stop.stop_requested()) {
                if (setXAttr(name) == 0)
                    ++added;
                ::removexattr(file.c_str(), name);
            }
        });

        auto hooks = makeCanonicalisingRestoreHooks(ignoredAcls);
        auto fd = valueOr(openFileReadonly(file), NIX_THROW_NATIVE_SYS_ERROR_HANDLER("opening %s", PathFmt(file)));
        /* Canonicalisation makes the file read-only, which keeps the other
           thread from changing attributes without CAP_DAC_OVERRIDE, so
           make it writable again every time. Only this thread touches
           `user.stripped`, so it must be gone however the race went. It
           also keeps the list from being empty, so that it is always
           read. */
        for (int i = 0; i < 10000; ++i) {
            chmod(file, 0644);
            ASSERT_EQ(setXAttr("user.stripped"), 0);
            ASSERT_NO_THROW(canonicalisePathMetaData(file, {.ignoredAcls = ignoredAcls}));
            ASSERT_FALSE(hasXAttr("user.stripped"));
            ASSERT_TRUE(hasXAttr("user.test"));

            chmod(file, 0644);
            ASSERT_EQ(setXAttr("user.stripped"), 0);
            ASSERT_NO_THROW(hooks->regularFileCreated(fd.get(), false));
            ASSERT_FALSE(hasXAttr("user.stripped"));
            ASSERT_TRUE(hasXAttr("user.test"));
        }

        EXPECT_GT(added, 0u) << "the attributes never changed, so this tested nothing";
    }
};

TEST_F(CanonicaliseXAttrsTest, removesAttributesThatAreNotIgnored)
{
    ASSERT_EQ(setXAttr("user.ignored"), 0);
    ASSERT_TRUE(hasXAttr("user.ignored"));
    ignoredAcls.insert("user.ignored");

    canonicalisePathMetaData(file, {.ignoredAcls = ignoredAcls});

    EXPECT_FALSE(hasXAttr("user.test"));
    EXPECT_TRUE(hasXAttr("user.ignored"));
}

/* If the attribute list grows between querying its size and reading it,
   reading it fails with ERANGE. Since `user.tagged` is ignored, it is
   never removed, so this doesn't race on removing attributes. */
TEST_F(CanonicaliseXAttrsTest, attributesAddedConcurrently)
{
    ignoredAcls.insert("user.tagged");
    canonicaliseWhileToggling("user.tagged");
}

/* An attribute can disappear between listing and removing it, in which
   case removing it fails with ENODATA. This races on reading the list as
   well. */
TEST_F(CanonicaliseXAttrsTest, attributesRemovedConcurrently)
{
    canonicaliseWhileToggling("user.tagged");
}

#endif

} // namespace nix
