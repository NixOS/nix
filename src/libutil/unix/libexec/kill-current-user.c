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
            /* TODO: Maybe report the error to the parent via a pipe? */
            fprintf(stderr, "cannot kill all processes running as the current user: %s\n", strerror(errno));
            exit(1);
        }
    }

    /* !!! We should really do some check to make sure that there are
       no processes left running under `uid', but there is no portable
       way to do so (I think).  The most reliable way may be `ps -eo
       uid | grep -q $uid'. */
}
