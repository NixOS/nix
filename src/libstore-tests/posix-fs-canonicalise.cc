#include <gtest/gtest.h>

#include "nix/store/globals.hh"
#include "nix/store/local-settings.hh"
#include "nix/store/posix-fs-canonicalise.hh"
#include "nix/util/file-system.hh"
#include "nix/util/system-error.hh"

#if NIX_SUPPORT_ACL
#  include <sys/xattr.h>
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

#endif

} // namespace nix
