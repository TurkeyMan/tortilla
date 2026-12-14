#pragma once

#include <cerrno>
#include <fcntl.h>
#include <sys/socket.h>
#include <unistd.h>

namespace tortilla::ipc
{

#ifdef __APPLE__
// Darwin has no accept4 or socket creation flags.
inline int configure(int fd, bool nonblocking)
{
    if (fd < 0) return -1;
    if (fcntl(fd, F_SETFD, FD_CLOEXEC) == 0 &&
        (!nonblocking || fcntl(fd, F_SETFL, O_NONBLOCK) == 0))
        return fd;
    const int error = errno;
    ::close(fd);
    errno = error;
    return -1;
}
#endif

inline int stream(bool nonblocking = false)
{
#ifdef __APPLE__
    return configure(::socket(AF_UNIX, SOCK_STREAM, 0), nonblocking);
#else
    return ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | (nonblocking ? SOCK_NONBLOCK : 0), 0);
#endif
}

inline int accept_client(int listener)
{
#ifdef __APPLE__
    return configure(::accept(listener, nullptr, nullptr), true);
#else
    return ::accept4(listener, nullptr, nullptr, SOCK_CLOEXEC | SOCK_NONBLOCK);
#endif
}

}  // namespace tortilla::ipc
