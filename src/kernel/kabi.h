#pragma once

/* Linux errno values used by the kernel */
#define EPERM        1
#define ENOENT       2
#define ESRCH        3
#define ENXIO        6
#define E2BIG        7
#define ENOEXEC      8
#define EBADF        9
#define ECHILD      10
#define EAGAIN      11
#define ENOMEM      12
#define EACCES      13
#define EFAULT      14
#define EBUSY       16
#define ENODEV      19
#define ENOTDIR     20
#define EISDIR      21
#define EINVAL      22
#define EMFILE      24
#define ENOTTY      25
#define ENOSPC      28
#define ESPIPE      29
#define EEXIST       17
#define EXDEV        18
#define EFBIG        27
#define EMLINK       31
#define ENOTEMPTY    39
#define ENOTSUP      95
#define EOPNOTSUPP   95
#define AT_SYMLINK_NOFOLLOW 0x100
#define AT_REMOVEDIR        0x200
#define AT_SYMLINK_FOLLOW   0x400
#define EROFS       30
#define EPIPE       32
#define ERANGE      34
#define ENAMETOOLONG 36
#define ENOSYS      38
#define ELOOP       40
#define EHOSTUNREACH 113
#define ENOTSOCK        88
#define EDESTADDRREQ    89
#define EMSGSIZE        90
#define ENOPROTOOPT     92
#define EPROTONOSUPPORT 93
#define EAFNOSUPPORT    97
#define EADDRINUSE      98
#define EADDRNOTAVAIL   99
#define ENETUNREACH    101
#define ENOTCONN       107
#define POLLIN   0x001
#define POLLPRI  0x002
#define POLLOUT  0x004
#define POLLERR  0x008
#define POLLHUP  0x010
#define POLLNVAL 0x020
#define ECONNRESET    104
#define EISCONN       106
#define ETIMEDOUT     110     // (already there)
#define ECONNREFUSED  111
#define EALREADY      114
#define EINPROGRESS   115
#define MSG_NOSIGNAL  0x4000

/* open() flags (Linux i386 values, octal) */
#define O_CREAT      0000100
#define O_EXCL       0000200
#define O_TRUNC      0001000
#define O_APPEND     0002000
#define O_NONBLOCK   0004000
#define O_DIRECTORY  0200000
#define O_NOFOLLOW   0400000
#define O_CLOEXEC    02000000

#define AT_FDCWD     (-100)

#define EINTR        4
#define EIO          5          // (already there)
#define ERESTARTSYS  512    