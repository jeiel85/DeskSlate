#include "fs.hpp"
#include "image.hpp"

#include <dirent.h>
#include <sys/stat.h>
#include <sys/inotify.h>
#include <sys/statfs.h>
#include <time.h>
#include <unistd.h>

#include <mutex>
#include <unordered_map>
#include <vector>

namespace pn {

static std::string g_root;
static std::vector<Volume> g_volumes = {{u'C', 3, "", u"Windows", false, true}, {u'Z', 9, "", u"Android", false, true}};

void fs_init(const std::string& root) {
    g_root = root;
    while (g_root.size() > 1 && g_root.back() == '/') g_root.pop_back();
    g_volumes[0].host = g_root;
    if (access("/", R_OK) != 0) g_volumes.back().listed = false;  // an app may not look there
}

std::u16string Volume::device() const { return u"\\Device\\HarddiskVolume" + std::u16string(1, static_cast<char16_t>(u'0' + number)); }
std::u16string Volume::name() const {
    return u"Volume{504e5400-0000-0000-0000-00000000000" + std::u16string(1, static_cast<char16_t>(u'0' + number)) + u"}";
}

const std::vector<Volume>& volumes() { return g_volumes; }

bool add_drive(const std::string& spec, bool optical) {
    if (spec.size() < 3 || spec[1] != '=' || spec[0] < 'D' || spec[0] > 'Y' || g_volumes.size() > 6) return false;
    Volume v{static_cast<char16_t>(spec[0]), static_cast<u32>(g_volumes.size() + 2), spec.substr(2), u"", true, true, optical};
    if (const size_t at = v.host.find('='); at != std::string::npos) {
        v.label = widen(v.host.substr(at + 1));
        v.host.resize(at);
    }
    while (v.host.size() > 1 && v.host.back() == '/') v.host.pop_back();
    for (Volume& o : g_volumes) {
        if (o.letter == v.letter) return false;
        if (o.letter == u'Z' && !optical) o.listed = false;
    }
    g_volumes.insert(g_volumes.end() - 1, v);  // Z: has everything, and comes last
    return true;
}

const Volume* volume_of(const std::string& host) {
    for (auto& v : g_volumes)
        if (host.compare(0, v.host.size(), v.host) == 0 && (host.size() == v.host.size() || host[v.host.size()] == '/') &&
            (v.letter == u'Z' || !v.host.empty()))
            return &v;
    return nullptr;
}

std::u16string device_path(const std::u16string& path) {
    const size_t at = path.compare(0, 4, u"\\??\\") == 0 ? 4 : 0;
    if (path.size() < at + 2 || path[at + 1] != u':') return path;
    for (auto& v : g_volumes)
        if ((path[at] & ~0x20) == v.letter) return v.device() + path.substr(at + 2);
    return path;
}

const std::string& fs_root() { return g_root; }

static bool ieq(const std::u16string& a, const std::u16string& b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        char16_t x = a[i], y = b[i];
        if (x >= u'a' && x <= u'z') x -= 32;
        if (y >= u'a' && y <= u'z') y -= 32;
        if (x != y) return false;
    }
    return true;
}

static bool starts_with_i(const std::u16string& s, const std::u16string& prefix) {
    return s.size() >= prefix.size() && ieq(s.substr(0, prefix.size()), prefix);
}

static std::u16string fold(std::u16string s) {
    for (char16_t& c : s)
        if (c >= u'a' && c <= u'z') c -= 32;
    return s;
}

// inotify hears nothing of what others do behind FUSE, as in the phone's shared storage.
static bool on_disk(const char* path) {
    struct statfs fs;
    return statfs(path, &fs) == 0 && fs.f_type != 0x65735546 /*FUSE*/;
}

// The names in a directory, for as long as its modification time stands. Most lookups are for
// files that are not there, and System32 has thousands that are.
//
// An installer changes a directory with every file it adds or takes away. So a large one is watched, and only
// what changed is brought up to date.
struct Listing {
    timespec changed{};
    dev_t dev = 0;
    ino_t ino = 0;
    bool settled = false;  // read long enough after the last change to have it all
    bool twins = false;    // there are names that differ in case only
    int watch = -1;
    std::unordered_map<std::u16string, std::string> names;  // folded, and as they are

    void add(const char* name) {
        auto [it, fresh] = names.emplace(fold(widen(name)), name);
        if (!fresh && it->second != name) twins = true;
    }
    bool read(const char* dir) {
        names.clear();
        twins = false;
        DIR* d = opendir(dir);
        if (!d) return false;
        while (dirent* e = readdir(d)) add(e->d_name);
        closedir(d);
        return true;
    }
};
static std::mutex g_listings_mu;
static std::unordered_map<std::string, Listing> g_listings;
static std::unordered_map<int, std::string> g_watched;  // the directory of each watch
static int g_watcher = -1;
constexpr size_t kLarge = 300;  // names, from which on a directory is watched

static void unwatch(Listing& l) {
    if (l.watch < 0) return;
    inotify_rm_watch(g_watcher, l.watch);
    g_watched.erase(l.watch);
    l.watch = -1;
    l.settled = false;
}

// Brings the listings of watched directories up to date. The host's kernel queues what happened as it happens.
static void hear_changes() {
    if (g_watched.empty()) return;
    alignas(inotify_event) char buf[16384];
    for (ssize_t n; (n = ::read(g_watcher, buf, sizeof buf)) > 0;) {
        for (char* p = buf; p < buf + n;) {
            auto* e = reinterpret_cast<inotify_event*>(p);
            p += sizeof *e + e->len;
            if (e->mask & IN_Q_OVERFLOW) {
                for (auto& [dir, l] : g_listings) unwatch(l);
                return;
            }
            auto w = g_watched.find(e->wd);
            if (w == g_watched.end()) continue;
            Listing& l = g_listings[w->second];
            if (e->mask & (IN_DELETE_SELF | IN_MOVE_SELF | IN_IGNORED | IN_UNMOUNT)) {
                unwatch(l);
            } else if (e->mask & (IN_CREATE | IN_MOVED_TO)) {
                l.add(e->name);
            } else if (l.twins) {
                unwatch(l);
            } else {
                l.names.erase(fold(widen(e->name)));
            }
        }
    }
}

bool read_link(const std::string& host, Link& out) {
    char buf[4096];
    const ssize_t n = readlink(host.c_str(), buf, sizeof buf);
    if (n <= 2) return false;
    std::string s(buf, static_cast<size_t>(n));
    out = {};
    if (s.starts_with("./")) out.relative = true, s.erase(0, 2);
    else if (s.starts_with("/././")) out.junction = true, s.erase(0, 4);
    else if (s.starts_with("/./")) s.erase(0, 2);
    else return false;
    if (s.ends_with("/.")) out.directory = true, s.resize(s.size() - 2);
    out.target = s;
    return true;
}

std::u16string link_target(const std::string& host, const Link& link) {
    if (link.relative) return dos_to_nt(host_to_dos(host.substr(0, host.rfind('/')))) + u"\\" + widen(link.target);
    // An app's directory has two names, /data/data/... and /data/user/0/..., and the link may have the other one.
    const std::string& to = link.target;
    struct stat root, sb;
    if (to.compare(0, g_root.size() + 1, g_root + "/") != 0 && stat(g_root.c_str(), &root) == 0)
        for (size_t end = to.size(); end && end != std::string::npos; end = to.rfind('/', end - 1))
            if (stat(to.substr(0, end).c_str(), &sb) == 0 && sb.st_dev == root.st_dev && sb.st_ino == root.st_ino)
                return dos_to_nt(host_to_dos(g_root + to.substr(end)));
    return dos_to_nt(host_to_dos(to));
}

// Finds the entry of dir whose name matches comp case-insensitively. `link`: it may be one.
static bool find_entry(const std::string& dir, const std::string& comp, std::string& out, bool& link) {
    link = true;
    struct stat sb;
    std::string exact = dir + "/" + comp;
    if (lstat(exact.c_str(), &sb) == 0) {
        out = comp;
        link = S_ISLNK(sb.st_mode);
        return true;
    }
    const char* path = dir.empty() ? "/" : dir.c_str();
    if (stat(path, &sb) != 0) return false;
    std::u16string want = fold(widen(comp));
    std::lock_guard lk(g_listings_mu);
    hear_changes();
    if (g_listings.size() > 512) {
        for (auto& [d, l] : g_listings) unwatch(l);
        g_listings.clear();
    }
    Listing& l = g_listings[dir];
    if (l.watch >= 0 && (l.dev != sb.st_dev || l.ino != sb.st_ino)) unwatch(l);  // another directory by that name
    if (l.watch < 0 && (!l.settled || l.changed.tv_sec != sb.st_mtim.tv_sec || l.changed.tv_nsec != sb.st_mtim.tv_nsec)) {
        // The watch comes first: what happens while the directory is read is then heard after it.
        if (l.names.size() >= kLarge && on_disk(path)) {
            if (g_watcher < 0) g_watcher = inotify_init1(IN_CLOEXEC | IN_NONBLOCK);
            if (g_watcher >= 0)
                l.watch = inotify_add_watch(g_watcher, path, IN_CREATE | IN_DELETE | IN_MOVED_FROM | IN_MOVED_TO | IN_DELETE_SELF | IN_MOVE_SELF | IN_ONLYDIR);
            if (l.watch >= 0) {
                // One directory has one watch, also when two paths lead there.
                std::string& whose = g_watched[l.watch];
                if (auto other = g_listings.find(whose); !whose.empty() && whose != dir && other != g_listings.end()) other->second.watch = -1, other->second.settled = false;
                whose = dir;
            }
        }
        timespec now;
        clock_gettime(CLOCK_REALTIME, &now);
        l.dev = sb.st_dev;
        l.ino = sb.st_ino;
        l.changed = sb.st_mtim;
        l.settled = (now.tv_sec - sb.st_mtim.tv_sec) * 1000000000ll + now.tv_nsec - sb.st_mtim.tv_nsec > 50000000;
        if (!l.read(path)) {
            unwatch(l);
            return false;
        }
    }
    auto it = l.names.find(want);
    if (it == l.names.end()) return false;
    out = it->second;
    return true;
}

static bool device_name(const std::u16string& name, std::u16string& dev) {
    static const char16_t* devs[] = {u"NUL", u"CON", u"CONIN$", u"CONOUT$", u"CONERR$", u"Nsi", u"MountPointManager", u"PntSound", u"PntAndroid"};
    for (auto* d : devs) {
        if (ieq(name, d)) {
            dev = d;
            return true;
        }
    }
    return false;
}

static NTSTATUS resolve(const std::u16string& nt_in, ResolvedPath& out, int links) {
    out = {};
    std::u16string p = nt_in;
    for (auto& c : p)
        if (c == u'/') c = u'\\';

    std::u16string drive_rel;  // path after "X:"
    char16_t drive = 0;
    auto take_drive = [&](size_t prefix) -> bool {
        if (p.size() < prefix + 2 || p[prefix + 1] != u':') return false;
        drive = p[prefix];
        if (drive >= u'a' && drive <= u'z') drive -= 32;
        drive_rel = p.substr(prefix + 2);
        return true;
    };

    if (starts_with_i(p, u"\\??\\") || starts_with_i(p, u"\\DosDevices\\") || starts_with_i(p, u"\\GLOBAL??\\")) {
        size_t pre = p.find(u'\\', 1) + 1;
        std::u16string rest = p.substr(pre);
        std::u16string dev;
        if (device_name(rest, dev)) {
            out.device = dev;
            return st::SUCCESS;
        }
        if (starts_with_i(rest, u"PIPE\\")) {  // \\.\pipe\name
            out.device = u"NamedPipe\\" + rest.substr(5);
            return st::SUCCESS;
        }
        // The names the mount manager gives volumes (nt/mount.cpp).
        if (starts_with_i(rest, u"Volume{"))
            for (auto& v : g_volumes)
                if (const std::u16string name = v.name(); starts_with_i(rest, name)) p = p.substr(0, pre) + v.drive() + rest.substr(name.size());
        if (!take_drive(pre)) {
            if (starts_with_i(rest, u"UNC\\")) return st::OBJECT_PATH_NOT_FOUND;
            return st::OBJECT_NAME_NOT_FOUND;
        }
    } else if (starts_with_i(p, u"\\SystemRoot")) {
        drive = u'C';
        drive_rel = u"\\Windows" + p.substr(11);
    } else if (starts_with_i(p, u"\\OSDataRoot")) {  // the drive with what Windows itself keeps
        drive = u'C';
        drive_rel = p.size() == 11 ? u"\\" : p.substr(11);
    } else if (starts_with_i(p, u"\\Device\\HarddiskVolume")) {
        size_t s = p.find(u'\\', 8);
        drive = u'C';
        for (auto& v : g_volumes)
            if (ieq(p.substr(0, s), v.device())) drive = v.letter;
        drive_rel = s == std::u16string::npos ? u"\\" : p.substr(s);
    } else if (starts_with_i(p, u"\\Device\\")) {
        out.device = p.substr(8);
        return st::SUCCESS;
    } else if (p.size() >= 2 && p[1] == u':') {
        take_drive(0);
    } else {
        return st::OBJECT_PATH_SYNTAX_BAD;
    }

    const Volume* volume = nullptr;
    for (auto& v : g_volumes)
        if (v.letter == drive) volume = &v;
    if (!volume) return st::OBJECT_PATH_NOT_FOUND;

    // Split into components.
    std::vector<std::u16string> comps;
    size_t i = 0;
    while (i < drive_rel.size()) {
        while (i < drive_rel.size() && drive_rel[i] == u'\\') ++i;
        size_t j = drive_rel.find(u'\\', i);
        if (j == std::u16string::npos) j = drive_rel.size();
        if (j > i) {
            std::u16string c = drive_rel.substr(i, j - i);
            if (c == u"..") {
                if (!comps.empty()) comps.pop_back();
            } else if (c != u".") {
                comps.push_back(c);
            }
        }
        i = j;
    }

    std::string cur = volume->host;
    out.parent_exists = true;
    for (size_t k = 0; k < comps.size(); ++k) {
        std::string name = narrow(comps[k]);
        std::string real;
        std::string dir = cur.empty() ? "/" : cur;
        bool last = k + 1 == comps.size();
        bool maybe = false;
        if (find_entry(dir == "/" ? "" : cur, name, real, maybe)) {
            cur = cur + "/" + real;
            if (Link link; !last && maybe && read_link(cur, link)) {
                std::u16string on = link_target(cur, link);
                for (size_t m = k + 1; m < comps.size(); ++m) on += u"\\" + comps[m];
                return links ? resolve(on, out, links - 1) : kTooManyLinks;
            }
        } else {
            if (!last) {
                out.parent_exists = false;
                out.host = cur + "/" + name;
                return st::OBJECT_PATH_NOT_FOUND;
            }
            cur = cur + "/" + name;
            out.host = cur;
            out.exists = false;
            return st::SUCCESS;
        }
    }
    if (cur.empty()) cur = "/";
    struct stat sb;
    // Windows' own library for audio devices needs its audio service, and that a sound card's driver:
    // who loads it gets ours (driver/audio).
    // An x64 program gets the x64 ones of our libraries.
    if (drive == u'C' && comps.size() == 3 && ieq(comps[1], u"SysWOW64") && ieq(comps[2], u"MMDevAPI.dll")) {
        const std::string ours = cur.substr(0, cur.rfind('/') + 1) + "pntaudio.dll";
        if (stat(ours.c_str(), &sb) == 0) cur = ours;
    }
    if (drive == u'C' && comps.size() == 3 && ieq(comps[1], u"System32")) {
        const bool audio = ieq(comps[2], u"MMDevAPI.dll") || (g_ec && ieq(comps[2], u"pntaudio.dll"));
        if (audio || (g_ec && ieq(comps[2], u"pntd3d.dll"))) {
            std::string ours = cur.substr(0, cur.rfind('/') + 1) + (audio ? "pntaudio" : "pntd3d") + (g_ec ? "64.dll" : ".dll");
            if (stat(ours.c_str(), &sb) == 0) cur = ours;
        }
    }
    out.host = cur;
    Link link;
    out.exists = stat(cur.c_str(), &sb) == 0 || read_link(cur, link);
    return st::SUCCESS;
}

NTSTATUS resolve_nt_path(const std::u16string& nt, ResolvedPath& out) { return resolve(nt, out, kMostLinks); }

std::u16string host_to_dos(const std::string& host) {
    const Volume* v = volume_of(host);
    if (!v) return {};
    std::string rel = host.substr(v->host.size());
    std::u16string out = v->drive();
    std::u16string w = widen(rel);
    for (auto& c : w)
        if (c == u'/') c = u'\\';
    out += w.empty() ? u"\\" : w;
    return out;
}

}  // namespace pn
