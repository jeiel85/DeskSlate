// Symbolic links and junctions. They are symbolic links of the host's (Link in fs.hpp), so only who makes them, reads them or
// looks at them without going where they lead has to know of them.
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cstring>
#include <mutex>
#include <vector>

#include "../file.hpp"
#include "../fs.hpp"
#include "../log.hpp"
#include "../syscall.hpp"
#include "volume.hpp"

namespace pn {

namespace {

constexpr u32 kSymlink = 0xA000000C, kMountPoint = 0xA0000003;  // IO_REPARSE_TAG_...
constexpr NTSTATUS kInvalidData = 0xC0000278, kOtherTag = 0xC0000277;  // STATUS_IO_REPARSE_DATA_INVALID, _TAG_MISMATCH

// The host's path of a target, of which not everything has to be there.
NTSTATUS host_of(std::u16string nt, std::string& out) {
    while (!nt.empty() && nt.back() == u'\\') nt.pop_back();
    ResolvedPath rp;
    NTSTATUS s = resolve_nt_path(nt, rp);
    if (s == st::OBJECT_PATH_NOT_FOUND && !rp.host.empty()) {
        const size_t slash = nt.rfind(u'\\');
        if (slash == std::u16string::npos) return s;
        s = host_of(nt.substr(0, slash), out);
        out += "/" + narrow(nt.substr(slash + 1));
        return s;
    }
    if (!nt_success(s)) return s;
    if (!rp.device.empty()) return kInvalidData;
    out = rp.host;
    return st::SUCCESS;
}

// A relative target as the host needs it, whose names have to be written as the files are: "..\Lib" -> "../lib".
std::string relative_host(const std::string& link, const std::u16string& target) {
    std::u16string at = dos_to_nt(host_to_dos(link.substr(0, link.rfind('/'))));
    std::string out;
    for (size_t i = 0; i < target.size();) {
        const size_t j = std::min(target.find_first_of(u"\\/", i), target.size());
        if (const std::u16string name = target.substr(i, j - i); !name.empty()) {
            at += u"\\" + name;
            ResolvedPath rp;
            const bool found = name != u"." && name != u".." && nt_success(resolve_nt_path(at, rp)) && rp.exists;
            out += (out.empty() ? "" : "/") + (found ? rp.host.substr(rp.host.rfind('/') + 1) : narrow(name));
        }
        i = j + 1;
    }
    return out;
}

// Puts something else in the place of the empty file or directory, or the link, that f is, and has f be that.
NTSTATUS replace(File& f, bool empty, const std::string& text) {
    const std::string temp = f.host_path + ".pnt-link";
    ::unlink(temp.c_str());
    auto make = [&] {
        if (!text.empty()) return ::symlink(text.c_str(), temp.c_str()) == 0;
        if (f.directory) return ::mkdir(temp.c_str(), 0755) == 0;
        const int fd = ::open(temp.c_str(), O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0644);
        return fd >= 0 && ::close(fd) == 0;
    };
    if (!make())
        return errno == EPERM || errno == EOPNOTSUPP || errno == ENOSYS ? st::INVALID_DEVICE_REQUEST : errno_status(errno);  // a card or the phone's storage
    // A directory has to go first: only another one takes its place.
    const bool was_directory = f.directory && empty;
    int e = 0;
    if ((was_directory ? ::rmdir(f.host_path.c_str()) : f.directory ? ::unlink(f.host_path.c_str()) : 0) != 0) e = errno;
    else if (::rename(temp.c_str(), f.host_path.c_str()) != 0) {
        e = errno;
        if (was_directory) ::mkdir(f.host_path.c_str(), 0755);
    }
    if (e) {
        if (::unlink(temp.c_str()) != 0) ::rmdir(temp.c_str());
        return errno_status(e);
    }
    const int fd = ::open(f.host_path.c_str(), text.empty() ? O_RDONLY | O_CLOEXEC : O_PATH | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return errno_status(errno);
    if (f.fd >= 0 && f.owns_fd) ::close(f.fd);
    f.fd = fd;
    f.owns_fd = true;
    if (!text.empty()) f.options |= FILE_OPEN_REPARSE_POINT;
    journal(f.host_path, kLinked);
    return st::SUCCESS;
}

// REPARSE_DATA_BUFFER: {tag, length of what follows, 0; where and how long are two names: the target and how to show it;
// for a symbolic link: 1 if relative; the names}.
NTSTATUS set_link(File& f, u64 in, u32 len) {
    if (len < 16 || len < 8u + *gp<u16>(in + 4)) return kInvalidData;
    const u32 tag = *gp<u32>(in);
    if (tag != kSymlink && tag != kMountPoint) {
        PN_INFO("[file] reparse points of the kind %x are not supported", tag);
        return st::INVALID_DEVICE_REQUEST;
    }
    const u32 names = tag == kSymlink ? 20 : 16, at = names + *gp<u16>(in + 8), bytes = *gp<u16>(in + 10);
    if (at + bytes > len || bytes < 2) return kInvalidData;
    std::u16string target(bytes / 2, 0);
    std::memcpy(target.data(), gp<void>(in + at), target.size() * 2);

    Link old, link;
    const bool linked = f.is_link() && read_link(f.host_path, old);
    if (linked && old.junction != (tag == kMountPoint)) return kOtherTag;
    if (tag == kMountPoint && !f.directory) return st::NOT_A_DIRECTORY;
    struct stat sb;
    if (!linked && !f.directory && (fstat(f.fd, &sb) != 0 || sb.st_size)) return kInvalidData;  // its data would be lost
    link.directory = f.directory;
    link.junction = tag == kMountPoint;
    link.relative = tag == kSymlink && (*gp<u32>(in + 16) & 1);
    if (link.relative && target[0] == u'\\') {  // from the root of the drive
        link.relative = false;
        target = dos_to_nt(host_to_dos(f.host_path).substr(0, 2)) + target;
    }
    if (link.relative) link.target = relative_host(f.host_path, target);
    else if (NTSTATUS s = host_of(target, link.target); !nt_success(s)) return s;
    if (link.target.empty()) return kInvalidData;
    PN_TRACE("    %s leads to %s", f.host_path.c_str(), link.text().c_str());
    return replace(f, !linked, link.text());
}

NTSTATUS get_link(const File& f, u64 out, u32 len, u64& info) {
    Link link;
    if (!f.is_link() || !read_link(f.host_path, link)) return st::NOT_A_REPARSE_POINT;
    std::u16string target, shown;
    if (link.relative) {
        target = widen(link.target);
        for (char16_t& ch : target)
            if (ch == u'/') ch = u'\\';
        shown = target;
    } else {
        target = link_target(f.host_path, link);
        shown = target.substr(4);  // without \??\ .
    }
    const u32 names = link.junction ? 16 : 20, first = static_cast<u32>(target.size() * 2), second = static_cast<u32>(shown.size() * 2);
    std::vector<u8> b(names + first + second + 4);
    auto put16 = [&](u32 at, u32 v) { b[at] = static_cast<u8>(v), b[at + 1] = static_cast<u8>(v >> 8); };
    const u32 tag = link.junction ? kMountPoint : kSymlink;
    std::memcpy(b.data(), &tag, 4);
    put16(4, static_cast<u32>(b.size() - 8));
    put16(10, first);
    put16(12, first + 2);
    put16(14, second);
    if (!link.junction) b[16] = link.relative;
    std::memcpy(&b[names], target.data(), first);
    std::memcpy(&b[names + first + 2], shown.data(), second);
    if (len < 8) return st::BUFFER_TOO_SMALL;
    info = std::min<u64>(len, b.size());
    std::memcpy(gp<void>(out), b.data(), info);
    return info < b.size() ? st::BUFFER_OVERFLOW : st::SUCCESS;
}

}  // namespace

bool File::is_link() const {
    Link link;
    return (options & FILE_OPEN_REPARSE_POINT) && dev == Device::Disk && !host_path.empty() && read_link(host_path, link);
}

int file_lstat(const std::string& path, struct stat& sb) {
    if (lstat(path.c_str(), &sb) != 0) return -1;
    if (!S_ISLNK(sb.st_mode)) return 0;
    Link link;
    if (!read_link(path, link)) return stat(path.c_str(), &sb);
    sb.st_size = 0;
    return 0;
}

u32 reparse_tag(const struct stat& sb, const std::string& path) {
    Link link;
    return !S_ISLNK(sb.st_mode) || !read_link(path, link) ? 0 : link.junction ? kMountPoint : kSymlink;
}

NTSTATUS link_fsctl(Call& c, const std::shared_ptr<File>& f) {
    NTSTATUS s;
    u64 info = 0;
    {
        std::lock_guard lk(f->mu);
        switch (c.arg32(5)) {
            case 0x900A4: s = set_link(*f, c.arg(6), c.arg32(7)); break;
            case 0x900A8: s = get_link(*f, c.arg(8), c.arg32(9), info); break;
            default: s = f->is_link() ? replace(*f, false, "") : st::NOT_A_REPARSE_POINT;
        }
    }
    if (nt_success(s) || s == st::BUFFER_OVERFLOW) complete_io(c, c.arg(1), c.arg(4), s, info);
    return s;
}

}  // namespace pn
