#pragma once
#include "platform/windows_compat.h"
#define LOCK_EX 1
#define LOCK_NB 2
inline int flock(int fd, int) {
    const intptr_t handle = _get_osfhandle(fd);
    if (handle == -1) { errno = EBADF; return -1; }
    OVERLAPPED overlap{};
    if (LockFileEx(reinterpret_cast<HANDLE>(handle),
                   LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY,
                   0, MAXDWORD, MAXDWORD, &overlap)) return 0;
    errno = EACCES;
    return -1;
}
