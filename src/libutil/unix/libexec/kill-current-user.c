#include <assert.h>
#include <grp.h>
#include <string.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <signal.h>
#include <stdbool.h>
#include <unistd.h>
#include <sys/syscall.h>

int main()
{
    /* We don't need stdin/stdout here. */
    close(STDIN_FILENO);
    close(STDOUT_FILENO);

    /* The parent is trusted to pass in the right values so we don't really
       need validation here other than sanity checks. */
    const char * uidS = getenv("UID");
    const char * gidS = getenv("GID");
    assert(uidS && gidS);

    errno = 0;
    uid_t uid = strtoul(uidS, NULL, 10);
    assert(!errno);
    gid_t gid = strtoul(gidS, NULL, 10);
    assert(!errno);

    assert(uid && gid); /* Just to be safe. */

    if (setgid(gid) == -1) {
        perror("setgid");
        exit(1);
    }

    /* Changing credentials unsets dumpability, so we don't need to worry about
       unprivileged processes ptracing us. */

    if (setgroups(0, NULL) == -1) {
        perror("setgroups");
        exit(1);
    }

    if (setuid(uid) == -1) {
        perror("setuid");
        exit(1);
    }

    /* The system call kill(-1, sig) sends the signal `sig' to all
       users to which the current process can send signals. The caller
       is responsible for dropping us to the appropriate uid. */

    while (true) {
#ifdef __APPLE__
        /* OSX's kill syscall takes a third parameter that, among
           other things, determines if kill(-1, signo) affects the
           calling process. In the OSX libc, it's set to true,
           which means "follow POSIX", which we don't want here */
        if (syscall(SYS_kill, -1, SIGKILL, false) == 0)
            break;
#else
        if (kill(-1, SIGKILL) == 0)
            break;
#endif
        if (errno == ESRCH || errno == EPERM)
            break; /* no more processes */
        if (errno != EINTR) {
            perror("kill");
            exit(1);
        }
    }

    /* !!! We should really do some check to make sure that there are
       no processes left running under `uid', but there is no portable
       way to do so (I think).  The most reliable way may be `ps -eo
       uid | grep -q $uid'. */
}
