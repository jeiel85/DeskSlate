// Opportunistic locks: see oplock.cpp.
#pragma once
#include <sys/stat.h>

#include "../file.hpp"
#include "../syscall.hpp"

namespace pn {

// FSCTL_REQUEST_OPLOCK, a request or an answer, and the older requests.
NTSTATUS oplock_request(Call& c, const std::shared_ptr<File>& f);

bool oplocks_exist();  // quick: whether anyone has one at all
// The file is about to change, or a handle to it is in the way. Tells those who asked to hear of it, all but `by`.
enum class OplockBreak { Contents, Handles, HandlesForOpen };
void oplock_break(const struct stat& sb, const File* by, OplockBreak why, u32 access = 0, u32 share = 0);
// Until they have answered, closed the file or died, or this thread ends. No lock held.
void oplock_wait(const struct stat& sb, const File* by, Thread* th);

inline void oplock_contents_change(int fd, const File* by) {
    struct stat sb;
    if (oplocks_exist() && fstat(fd, &sb) == 0) oplock_break(sb, by, OplockBreak::Contents);
}
inline void oplock_handles_close(const std::string& host_path, const File* by, Thread* th) {
    struct stat sb;
    if (!oplocks_exist() || lstat(host_path.c_str(), &sb) != 0) return;
    oplock_break(sb, by, OplockBreak::Handles);
    oplock_wait(sb, by, th);
}

// Ends the request of a handle, if it has one: that with this status block, that of this thread, or because it closes.
bool oplock_cancel(File& f, u64 iosb, Thread* th, bool closing);
// Another process broke this one's lock (RpcOp::OplockBreak).
void oplock_ended(u64 id, u32 to, u32 flags, u32 access, u32 share);
void oplock_process_gone(i32 host_pid);  // ke lock held

}  // namespace pn
