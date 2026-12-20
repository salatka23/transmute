#pragma once

#include <cerrno>
#include <fcntl.h>

namespace transmute::win64::darwin {

// APFS can return ENOENT when two descriptors use O_NOFOLLOW | O_CREAT
// simultaneously on a missing file. Elect one creator with O_EXCL, then
// reopen the winning inode without O_CREAT. Callers must still fstat the
// resulting descriptor and verify the metadata shape they expect.
inline int open_state_file(int directory, const char* name, bool create = true) {
    constexpr int flags = O_RDWR | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK;
    int fd = openat(directory,name,flags);
    if (fd >= 0 || !create || errno != ENOENT) return fd;
    fd = openat(directory,name,flags | O_CREAT | O_EXCL,0600);
    if (fd < 0 && errno == EEXIST) fd = openat(directory,name,flags);
    return fd;
}

} // namespace transmute::win64::darwin
