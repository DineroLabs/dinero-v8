#pragma once

#ifndef _WIN32
#include <cerrno>
#if defined(__APPLE__)
#include <stdio.h>
#elif defined(__linux__)
#include <linux/fs.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

namespace util {
// Both names are relative to the same open directory. The kernel must refuse
// an existing destination atomically. Callers handle directory durability.
inline bool RenameNoReplaceAt(int directory, const char* from, const char* to) {
#if defined(__APPLE__)
    return ::renameatx_np(directory, from, directory, to, RENAME_EXCL) == 0;
#elif defined(__linux__) && defined(SYS_renameat2)
    // bionic has no libc wrapper on all supported Android API levels.
    return ::syscall(SYS_renameat2, directory, from, directory, to, RENAME_NOREPLACE) == 0;
#else
    errno = ENOTSUP;
    return false;
#endif
}
}
#endif
