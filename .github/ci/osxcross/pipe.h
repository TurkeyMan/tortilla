#pragma once
// The open SDK predates macOS 27's pipe2. Both callers only use O_CLOEXEC.
#include <cerrno>
#include <fcntl.h>
#include <unistd.h>
inline int pipe2(int fds[2], int flags)
{
    if (flags != O_CLOEXEC) { errno = EINVAL; return -1; }
    if (pipe(fds) != 0) return -1;
    if (fcntl(fds[0], F_SETFD, FD_CLOEXEC) == 0 && fcntl(fds[1], F_SETFD, FD_CLOEXEC) == 0) return 0;
    const int error = errno;
    close(fds[0]);
    close(fds[1]);
    fds[0] = fds[1] = -1;
    errno = error;
    return -1;
}
