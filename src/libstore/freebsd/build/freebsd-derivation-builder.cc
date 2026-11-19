#include "unix-derivation-builder-impl.hh"
#include "freebsd-derivation-builder.hh"
#include "chroot-derivation-builder.hh"
#include "chroot-freebsd-derivation-builder.hh"

#include "nix/util/freebsd-jail.hh"
#include "nix/util/util.hh"
#include "nix/store/filetransfer.hh"
#include "nix/util/system-error.hh"
#include "nix/util/file-system.hh"
#include "nix/util/result.hh"

#include <stdlib.h>
#include <string.h>

#include <db.h>
#include <pwd.h>
#include <sys/mount.h>
#include <netlink/netlink_snl.h>
#include <netlink/netlink_snl_route.h>
#include <net/if.h>
#include <sys/param.h>
#include <sys/jail.h>
#include <sys/sockio.h>
#include <jail.h>
#include <fcntl.h>
#include <sys/procctl.h>
#include <sys/resource.h>
#include <sys/ucred.h>

namespace nix {

FreeBSDDerivationBuilder::~FreeBSDDerivationBuilder() {}

void FreeBSDDerivationBuilder::startChild(Descriptor builderOut)
{
    /* A builtin builder is our own code rather than a program, so it can
       only run in a forked copy of us, which sets itself up in runChild(). */
    if (drv.isBuiltin()) {
        UnixDerivationBuilderImpl::startChild(builderOut);
        return;
    }

    freebsd::Embryo embryo;
    configureEmbryo(embryo, builderOut);

    /* A failure to load the builder is thrown here, so unlike runChild()
       there is no setup to report back through the log. */
    pid = std::move(embryo).exec(drv.builder, getBuilderArgs(), getBuilderEnv());
    childSetsUp = false;
}

freebsd::Embryo & FreeBSDDerivationBuilder::configureEmbryo(freebsd::Embryo & embryo, Descriptor builderOut)
{
    /* Everything below is what runChild() and commonChildInit() do in a
       forked child, done from the outside instead. Anything not done here
       the embryo starts without: it has no other file descriptors, blocks
       no signals, and gives every signal its default disposition. */

    /* Put the child in a separate session (and thus a separate process
       group) so that it has no controlling terminal (meaning that e.g. ssh
       cannot open /dev/tty) and it doesn't receive terminal signals.
       Standard output and error go to the log, and standard input is the
       null device. */
    auto slave = openSlaveFd(builderOut);
    embryo.setsid()
        .setFd(STDOUT_FILENO, slave.get())
        .setFd(STDERR_FILENO, slave.get())
        .setFd(STDIN_FILENO, openNullFD().get());

    confineEmbryo(embryo);

    /* Disable core dumps by default. */
    embryo.setRlimit(RLIMIT_CORE, {0, RLIM_INFINITY});

    /* The builder needs a predictable umask that is not group-writable,
       since registerOutputs rejects those as defense-in-depth. An embryo's
       is always `CMASK`, 022, which is exactly that. */

    /* Don't let the builder gain privileges through setuid or setgid
       programs. */
    if (!localSettings.allowNewPrivileges) {
        int enable = PROC_NO_NEW_PRIVS_ENABLE;
        embryo.procctl(PROC_NO_NEW_PRIVS_CTL, &enable);
    }

    /* If we are running in `build-users' mode, then run as the user we
       allocated, dropping all root privileges. Unlike setUser() in a forked
       child, this happens before the builder exists, so there is no death
       signal to preserve and no window in which killUser() would miss it. */
    if (buildUser) {
        /* Preserve supplementary groups of the build user, to allow admins
           to specify groups such as "kvm". */
        auto gids = buildUser->getSupplementaryGIDs();
        struct setcred cred = SETCRED_INITIALIZER;
        cred.sc_uid = cred.sc_ruid = cred.sc_svuid = buildUser->getUID();
        cred.sc_gid = cred.sc_rgid = cred.sc_svgid = buildUser->getGID();
        cred.sc_supp_groups_nb = gids.size();
        cred.sc_supp_groups = gids.data();
        embryo.setCred(
            SETCREDF_UID | SETCREDF_RUID | SETCREDF_SVUID | SETCREDF_GID | SETCREDF_RGID | SETCREDF_SVGID
                | SETCREDF_SUPP_GROUPS,
            cred);
    }

    return embryo;
}

freebsd::Embryo & FreeBSDDerivationBuilder::confineEmbryo(freebsd::Embryo & embryo)
{
    /* Without a sandbox, the builder runs in our root. */
    return embryo.chroot().chdir(tmpDirFd.get());
}

namespace {

struct PasswordEntry
{
    std::string name;
    uid_t uid;
    gid_t gid;
    std::string description;
    std::filesystem::path home;
    std::filesystem::path shell;
};

using UniqueDB = std::unique_ptr<::DB, decltype([](::DB * db) {
                                     if (db)
                                         (db->close)(db);
                                 })>;

// Database open flags from FreeBSD, in case they're necessary for compatibility
static constexpr HASHINFO dbFlags = {
    .bsize = 4096,
    .ffactor = 32,
    .nelem = 256,
    .cachesize = 2 * 1024 * 1024,
    .hash = nullptr,
    .lorder = BIG_ENDIAN,
};

// Password database version
// Version 4 has been current since 2003
static const uint8_t dbVersion = 4;

static void serializeString(std::vector<uint8_t> & buf, const std::string & str)
{
    buf.insert(buf.end(), str.begin(), str.end());
    buf.push_back(0);
}

static void serializeInt(std::vector<uint8_t> & buf, uint32_t num)
{
    // Always big endian
    buf.push_back((num >> 24) & 0xff);
    buf.push_back((num >> 16) & 0xff);
    buf.push_back((num >> 8) & 0xff);
    buf.push_back((num >> 0) & 0xff);
}

static std::vector<uint8_t> byNameKey(const std::string & name)
{
    std::vector<uint8_t> buf{_PW_VERSIONED(_PW_KEYBYNAME, dbVersion)};
    buf.reserve(1 + name.size());
    // We can't use serializeString since that's null terminated
    buf.insert(buf.end(), name.begin(), name.end());

    return buf;
}

static std::vector<uint8_t> byNumKey(uint32_t num)
{
    std::vector<uint8_t> buf{_PW_VERSIONED(_PW_KEYBYNUM, dbVersion)};
    serializeInt(buf, num);

    return buf;
}

static std::vector<uint8_t> byUidKey(uid_t uid)
{
    std::vector<uint8_t> buf{_PW_VERSIONED(_PW_KEYBYUID, dbVersion)};
    serializeInt(buf, uid);

    return buf;
}

static void createPasswordFiles(std::filesystem::path & chrootRootDir, std::vector<PasswordEntry> & users)
{
    auto db =
        UniqueDB(::dbopen((chrootRootDir / "etc/pwd.db").c_str(), O_CREAT | O_RDWR | O_EXCL, 0644, DB_HASH, &dbFlags));

    if (!db)
        throw SysError("could not create password database");

    auto dbInsert = [&db](std::vector<uint8_t> keyBuf, std::vector<uint8_t> & valueBuf) {
        DBT key = {keyBuf.data(), keyBuf.size()};
        DBT value = {valueBuf.data(), valueBuf.size()};

        if ((db->put)(db.get(), &key, &value, R_NOOVERWRITE) == -1) {
            throw SysError("could not write to password database");
        }
    };

    // Annoyingly DBT doesn't have const pointers so we need this whole shuffle
    std::string versionKeyStr(_PWD_VERSION_KEY);
    std::vector<uint8_t> versionKey(versionKeyStr.begin(), versionKeyStr.end());
    std::vector<uint8_t> versionValue{dbVersion};
    dbInsert(versionKey, versionValue);

    for (const auto & [i, user] : enumerate(users)) {
        // flags for non-empty fields
        uint32_t fields = _PWF_NAME | _PWF_PASSWD | _PWF_UID | _PWF_GID | _PWF_GECOS | _PWF_DIR | _PWF_SHELL;

        std::vector<uint8_t> buf;
        serializeString(buf, user.name);
        // pw_password is always "*" in the insecure database
        serializeString(buf, std::string("*"));
        serializeInt(buf, user.uid);
        serializeInt(buf, user.gid);
        // pw_change = 0 means no requirement to change password
        serializeInt(buf, 0);
        // pw_class is empty since we don't make a class database
        serializeString(buf, std::string(""));
        serializeString(buf, user.description);
        serializeString(buf, user.home);
        serializeString(buf, user.shell);
        // pw_expire = 0 means password does not expire
        serializeInt(buf, 0);
        serializeInt(buf, fields);

        dbInsert(byNameKey(user.name), buf);
        // _PW_KEYBYNUM is 1-indexed
        dbInsert(byNumKey(i + 1), buf);
        dbInsert(byUidKey(user.uid), buf);
    }

    // FreeBSD libc doesn't use /etc/passwd, but some software might
    std::string passwdContent;
    for (const auto & user : users) {
        passwdContent.append(
            fmt("%s:*:%d:%d:%s:%s:%s\n",
                user.name,
                user.uid,
                user.gid,
                user.description,
                user.home.native(),
                user.shell.native()));
    }

    writeFile(chrootRootDir / "etc/passwd", passwdContent);

    // No need to make /etc/master.passwd or /etc/spwd.db,
    // our build user wouldn't be able to read them anyway
}

} // namespace

template<size_t N>
struct iovec iovFromMutableBuffer(std::array<char, N> & array)
{
    return {
        .iov_base = static_cast<void *>(array.data()),
        .iov_len = N,
    };
}

template<size_t N>
struct iovec iovFromStaticSizedString(const char (&array)[N])
{
    return {
        .iov_base = const_cast<void *>(static_cast<const void *>(array)),
        .iov_len = N,
    };
}

struct iovec iovFromDynamicSizeString(const std::string & s)
{
    return {
        .iov_base = const_cast<void *>(static_cast<const void *>(s.c_str())),
        .iov_len = s.length() + 1,
    };
}

void ChrootFreeBSDDerivationBuilder::cleanupBuild(bool force)
{
    autoDelJail->remove();
    ChrootDerivationBuilder::cleanupBuild(force);
}

void ChrootFreeBSDDerivationBuilder::prepareSandbox()
{
    ChrootDerivationBuilder::prepareSandbox();

    std::vector<PasswordEntry> users{
        {
            .name = "root",
            .uid = 0,
            .gid = 0,
            .description = "Nix build user",
            .home = store->getLocalSettings().sandboxBuildDir,
            .shell = "/noshell",
        },
        {
            .name = "nixbld",
            .uid = buildUser->getUID(),
            .gid = sandboxGid(),
            .description = "Nix build user",
            .home = store->getLocalSettings().sandboxBuildDir,
            .shell = "/noshell",
        },
        {
            .name = "nobody",
            .uid = 65534,
            .gid = 65534,
            .description = "Nobody",
            .home = "/",
            .shell = "/noshell",
        },
    };

    createPasswordFiles(chrootRootDir, users);

    // FreeBSD doesn't have a group database, just write a text file
    writeFile(
        chrootRootDir / "etc/group",
        fmt("root:x:0:\n"
            "nixbld:!:%1%:\n"
            "nogroup:x:65534:\n",
            sandboxGid()));

    // Linux waits until after entering the child to start mounting so it doesn't
    // pollute the root mount namespace.
    // FreeBSD doesn't have mount namespaces, so there's no reason to wait.

    auto devpath = chrootRootDir / "dev";
    createDir(devpath, 0555);
    createDir(chrootRootDir / "bin", 0555);

    std::array<char, 255> errmsg{};
    std::array<::iovec, 8> iov = {
        iovFromStaticSizedString("fstype"),
        iovFromStaticSizedString("devfs"),
        iovFromStaticSizedString("fspath"),
        iovFromDynamicSizeString(devpath.native()),
        iovFromStaticSizedString("ruleset"),
        iovFromStaticSizedString("4"),
        iovFromStaticSizedString("errmsg"),
        iovFromMutableBuffer(errmsg),
    };

    if (nmount(iov.data(), iov.size(), 0) < 0)
        throw SysError("failed to mount jail /dev: %1%", std::string_view(errmsg.data()));

    autoDelJail->childrenMounts.emplace_back(devpath);

    for (const auto & [target, chrootPath] : pathsInChroot) {
        std::filesystem::path path = chrootRootDir / target.relative_path();

        auto maybeSt = maybeLstat(chrootPath.source);
        if (!maybeSt) {
            if (chrootPath.optional)
                continue; /* Skip mounting this path. */
            else
                throw SysError("getting attributes of path %1%", PathFmt(chrootPath.source));
        }

        /* Mount points must exist and be the right type. */
        if (S_ISDIR(maybeSt->st_mode)) {
            createDirs(path);
        } else if (S_ISLNK(maybeSt->st_mode)) {
            createDirs(path.parent_path());
            copyFile(chrootPath.source, path, /*contents=*/false);
            continue;
        } else {
            createDirs(path.parent_path());
            writeFile(path, "");
        }

        std::array<::iovec, 8> iov = {
            iovFromStaticSizedString("fstype"),
            iovFromStaticSizedString("nullfs"),
            iovFromStaticSizedString("fspath"),
            iovFromDynamicSizeString(path.native()),
            iovFromStaticSizedString("target"),
            iovFromDynamicSizeString(chrootPath.source.native()),
            iovFromStaticSizedString("errmsg"),
            iovFromMutableBuffer(errmsg),
        };

        debug("setting up a nullfs mount from %1% to %2%", PathFmt(chrootPath.source), PathFmt(path));

        int flags = 0;
        if (store->isInStore(target.native()))
            /* While we are at it, enforce invariants about store paths. Anything located at the "logical" store
               location must be readonly (file permission canonicalisation enforces this on the host filesystem).
               Also the store must never contain setuid binaries for the same reason. This is just defense-in-depth. */
            flags = MNT_RDONLY | MNT_NOSUID;

        if (nmount(iov.data(), iov.size(), flags) < 0)
            throw SysError("failed to mount nullfs for %1%: %2%", PathFmt(path), std::string_view(errmsg.data()));

        autoDelJail->childrenMounts.emplace_back(path);
    }

    /* Fixed-output derivations typically need to access the
       network, so give them access to /etc/resolv.conf and so
       on. */
    if (!derivationType.isSandboxed()) {
        // Only use nss functions to resolve hosts and
        // services. Don’t use it for anything else that may
        // be configured for this system. This limits the
        // potential impurities introduced in fixed-outputs.
        writeFile(chrootRootDir / "etc/nsswitch.conf", "hosts: files dns\nservices: files\n");

        /* N.B. it is realistic that these paths might not exist. It
           happens when testing Nix building fixed-output derivations
           within a pure derivation. */
        for (std::filesystem::path path : {"/etc/resolv.conf", "/etc/services", "/etc/hosts"}) {
            if (pathExists(path)) {
                // This means if your network config changes during a FOD build,
                // the DNS in the sandbox will be wrong. However, this is pretty unlikely
                // to actually be a problem, because FODs are generally pretty fast,
                // and machines with often-changing network configurations probably
                // want to run resolved or some other local resolver anyway.
                //
                // There's also just no simple way to do this correctly, you have to manually
                // inotify watch the files for changes on the outside and update the sandbox
                // while the build is running (or at least that's what Flatpak does).
                //
                // I also just generally feel icky about modifying sandbox state under a build,
                // even though it really shouldn't be a big deal. -K900
                copyFile(path, chrootRootDir / path.relative_path(), true);
            }
        }

        if (fileTransferSettings.caFile.get() && pathExists(fileTransferSettings.caFile.get().value())) {
            // For the same reasons as above, copy the CA certificates file too.
            // It should be even less likely to change during the build than resolv.conf.
            createDirs(chrootRootDir / "etc/ssl/certs");
            copyFile(
                fileTransferSettings.caFile.get().value(), chrootRootDir / "etc/ssl/certs/ca-certificates.crt", true);
        }
    }
}

void ChrootFreeBSDDerivationBuilder::startChild(Descriptor builderOut)
{
    using namespace nix::unix;

    int jid;

    if (derivationType.isSandboxed()) {
        jid = jail_setv(
            JAIL_CREATE,
            "persist",
            "true",
            "path",
            chrootRootDir.c_str(),
            "host.hostname",
            "localhost",
            // TODO: Make our own ruleset
            "vnet",
            "new",
            nullptr);
        if (jid < 0) {
            throw SysError("failed to create jail (isolated network): %1%", jail_errmsg);
        }
        autoDelJail->jid = jid;

        // Everything from here to the end of the block is setting up the network
        // code adapted from freebsd/sbin/ifconfig/af_inet.c, in_exec_nl
        //
        // This is our own code, which has to run in the jail to talk to its
        // network stack, so unlike the builder it is still a forked copy of us.
        //
        // TODO make this work without fork. It would be very nice if we could
        // set up the loopback interface for the jail outside the jail.
        Pid helper = startProcess([&]() {
            closeExtraFDs();
            enterChroot();

            struct snl_state ss = {};
            if (!snl_init(&ss, NETLINK_ROUTE)) {
                throw SysError("Failed to init netlink connection");
            }

            struct snl_writer nw = {};
            snl_init_writer(&ss, &nw);
            struct nlmsghdr * hdr = snl_create_msg_request(&nw, NL_RTM_NEWADDR);
            struct ifaddrmsg * ifahdr = snl_reserve_msg_object(&nw, struct ifaddrmsg);

            ifahdr->ifa_family = AF_INET;
            ifahdr->ifa_prefixlen = 8;
            ifahdr->ifa_index = if_nametoindex("lo0");
            snl_add_msg_attr_ip4(&nw, IFA_LOCAL, (const struct in_addr *) "\x7f\x00\x00\x01");

            int off = snl_add_msg_attr_nested(&nw, IFA_FREEBSD);
            snl_add_msg_attr_u32(&nw, IFAF_FLAGS, IFF_LOOPBACK | IFF_UP);
            snl_end_attr_nested(&nw, off);

            if (!(hdr = snl_finalize_msg(&nw)) || !snl_send_message(&ss, hdr)) {
                snl_free(&ss);
                throw SysError("failed to sendoff netlink message");
            }

            struct snl_errmsg_data e = {};
            snl_read_reply_code(&ss, hdr->nlmsg_seq, &e);
            if (e.error_str != nullptr) {
                snl_free(&ss);
                throw SysError("failed to configure loopback interface: %1%", e.error_str);
            }
            snl_free(&ss);
            _exit(0);
        });

        /* TODO: Capture the error from the helper? */
        if (auto status = helper.wait(); !statusOk(status)) {
            throw Error("failed to configure loopback address: %s", statusToString(status));
        }
    } else {
        jid = jail_setv(
            JAIL_CREATE,
            "persist",
            "true",
            // 4 is the most restrictive devfs ruleset that meets our needs
            // which is found in the default installation. Trying to add
            // another one is a huge pain...
            "devfs_ruleset",
            "4",
            "path",
            chrootRootDir.c_str(),
            "host.hostname",
            "localhost",
            "ip4",
            "inherit",
            "ip6",
            "inherit",
            "allow.raw_sockets",
            "true",
            nullptr);
        if (jid < 0) {
            throw SysError("failed to create jail (networked): %1%", jail_errmsg);
        }
        autoDelJail->jid = jid;
    }

    FreeBSDDerivationBuilder::startChild(builderOut);
}

freebsd::Embryo & ChrootFreeBSDDerivationBuilder::confineEmbryo(freebsd::Embryo & embryo)
{
    /* This also gives it the jail's root. */
    embryo.jailAttach(autoDelJail->jid);

    /* Open the build directory through its mount inside the jail, rather
       than using `tmpDirFd`, which refers to it outside the jail's root. A
       working directory outside its root would let the builder escape the
       jail with `..`. */
    auto dir = chrootRootDir / tmpDirInSandbox().relative_path();
    auto dirFd = valueOr(
        openDirectory(dir, FinalSymlink::DontFollow),
        NIX_THROW_NATIVE_SYS_ERROR_HANDLER("opening the build directory %s", PathFmt(dir)));
    return embryo.chdir(dirFd.get());
}

void ChrootFreeBSDDerivationBuilder::enterChroot()
{
    using namespace nix::unix;

    /* Close all other file descriptors. This must happen before
       jail_attach for FreeBSD. */
    closeExtraFDs();

    if (jail_attach(autoDelJail->jid) < 0) {
        throw SysError("failed to attach to jail");
    }
}

void ChrootFreeBSDDerivationBuilder::addDependencyImpl(const StorePath & path)
{
    throw UnimplementedError(
        "adding store path '%s' to the sandbox is not implemented (recursive-nix)", store->printStorePath(path));
}

} // namespace nix
