#pragma once

#include "nix/util/file-descriptor.hh"

#include <utility>

#ifndef _WIN32
#  include <unistd.h>
#endif

namespace nix {

/**
 * Take ownership of previous stdin/stdout file descriptors and replaced them
 * with `/dev/null` to avoid accidentally inheriting both ends of the connection
 * FDs when spawning subprocesses.
 *
 * We already practice fd hygiene but not when it comes to stdio file descriptors.
 */
inline std::pair<AutoCloseFD, AutoCloseFD> takeStdioDescriptors()
{
    AutoCloseFD nullFd = openNullFD();
    /* Move these out of the way first. */
    AutoCloseFD fromFd = dupDescriptor(getStandardInput());
    AutoCloseFD toFd = dupDescriptor(getStandardOutput());
#ifndef _WIN32
    /* Now point stdin/stdout to /dev/null. */
    for (Descriptor fd : {STDIN_FILENO, STDOUT_FILENO}) {
        if (::dup2(nullFd.get(), fd) == -1)
            throw NativeSysError("redirecting stdio descriptors to '/dev/null'");
    }
#else
    windows::setHandleInheritability(nullFd.get(), true);
    /* This is probably not entirely correct: https://github.com/MicrosoftDocs/Console-Docs/issues/95
       and we need to muck with CRT too... Probably not worth the trouble at the moment. */
    for (DWORD stdHandle : {STD_INPUT_HANDLE, STD_OUTPUT_HANDLE}) {
        if (!::SetStdHandle(stdHandle, nullFd.get()))
            throw SysError("redirecting stdio descriptors to 'NUL'");
    }
    /* Leak the NUL handle since it's now the stdio/stdout. */
    nullFd.release();
#endif
    return {std::move(fromFd), std::move(toFd)};
}

} // namespace nix
