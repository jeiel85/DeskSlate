// Opportunistic locks. Who has a file open asks to hear of it before somebody else changes the file or needs it closed
// (FSCTL_REQUEST_OPLOCK). The request stays open until then: that is the lock, and its end is the message.
//
// There are the two that several can have at once: R, which ends when the contents change, and RH, which also ends when
// this handle is in the way of another. Then the other one waits until the holder has closed the file or answered.
// The locks for one alone (with W, and the older kinds) are not granted, which is an answer every holder has to expect.
// Not here: locks on directories, and that the directory above a file with a lock gets another name.
//
// The table of locks is the session's, for the ke lock. The open requests are their process's, for oplock_mutex(): another
// process that breaks one asks for it with RpcOp::OplockBreak. Lock order: oplock_mutex(), wait_mutex(), the ke lock.
#include "oplock.hpp"

#include <algorithm>
#include <list>

#include "../ke.hpp"
#include "../log.hpp"
#include "../thread.hpp"
#include "../win32k/session.hpp"
#include "alpc.hpp"

namespace pn {

namespace {

constexpr NTSTATUS kSwitched = 0x215, kHandleClosed = 0x216, kCancelled = 0xC0000120, kNotGranted = 0xC00000E2, kInvalidProtocol = 0xC00000E3;
constexpr u32 R = 1, H = 2, W = 4;
constexpr u32 kAsks = 1, kAnswers = 2;       // REQUEST_OPLOCK_INPUT_FLAG_
constexpr u32 kAnswerDue = 1, kModes = 2;    // REQUEST_OPLOCK_OUTPUT_FLAG_

struct Input {
    u16 version, length;
    u32 level, flags;
};
struct Output {
    u16 version, length;
    u32 from, to, flags, access;
    u16 share, pad;
};
static_assert(sizeof(Input) == 12 && sizeof(Output) == 24);

struct Grant {
    u64 id = 0;  // 0: free
    u64 dev = 0, ino = 0;
    i32 host_pid = 0;
    u64 file = 0;      // the File there
    u32 level = 0;
    bool due = false;  // it was broken, and the holder has not answered
};
struct Table {
    std::atomic<u32> used{0};
    u64 last = 0;
    Grant grants[256];
};
Table& table() { return win32k::shared_state<Table>(win32k::SLOT_OPLOCKS); }

struct Request {
    u64 id = 0;
    File* file = nullptr;
    u32 level = 0;
    std::weak_ptr<Thread> thread;
    std::shared_ptr<Event> event;
    std::shared_ptr<Object> port;
    u64 port_key = 0, apc = 0, context = 0, out = 0;
    LateStatus iosb;
};

std::mutex& oplock_mutex() {
    static std::mutex m;
    return m;
}
std::list<Request>& requests() {
    static auto* l = new std::list<Request>;
    return *l;
}

// A request ends. oplock_mutex() held.
void finish(std::list<Request>::iterator it, NTSTATUS s, u32 to, u32 flags = 0, u32 access = 0, u32 share = 0) {
    Request r = std::move(*it);
    requests().erase(it);
    const bool says = s < 0x80000000;
    if (says) *gp<Output>(r.out) = {1, sizeof(Output), r.level, to, flags, access, static_cast<u16>(share), 0};
    const u64 info = says ? sizeof(Output) : 0;
    std::lock_guard lk(wait_mutex());
    r.iosb.put(s, info);
    if (r.event) r.event->set(true);
    r.file->io_done = true;
    if (r.apc) {
        if (auto th = r.thread.lock()) th->apcs.push_back(Apc{r.apc, r.context, r.iosb.at, 0});
    } else if (r.port && r.context) {
        iocp_post(r.port.get(), r.port_key, r.context, s, info);
    }
    wake_waiters();
}

std::list<Request>::iterator request_of(const File& f) {
    auto& all = requests();
    return std::find_if(all.begin(), all.end(), [&](auto& r) { return r.file == &f; });
}

// ke lock held.
void give_back(Grant& g) {
    g = {};
    table().used.fetch_sub(1);
}

Grant* grant_of(const File& f) {
    for (Grant& g : table().grants)
        if (g.id && g.host_pid == getpid() && g.file == reinterpret_cast<u64>(&f)) return &g;
    return nullptr;
}

// Those who wait for an answer look again, here and in the other processes.
void answered() {
    {
        std::lock_guard lk(wait_mutex());
        wake_waiters();
    }
    ke::wake_holders(~0ull);
}

bool others(const Grant& g, const struct stat& sb, const File* by) {
    return g.id && g.dev == static_cast<u64>(sb.st_dev) && g.ino == static_cast<u64>(sb.st_ino) &&
           !(g.host_pid == getpid() && g.file == reinterpret_cast<u64>(by));
}

// What an open asks for, without the generic rights.
u32 specific(u32 access) {
    u32 a = access & 0x01FFFFFF;
    if (access & 0x80000000) a |= 0x120089;
    if (access & 0x40000000) a |= 0x120116;
    if (access & 0x20000000) a |= 0x1200A0;
    if (access & 0x10000000) a |= 0x1F01FF;
    return a;
}

}  // namespace

bool oplocks_exist() { return win32k::session_has(win32k::SLOT_OPLOCKS) && table().used.load(std::memory_order_relaxed); }

void oplock_ended(u64 id, u32 to, u32 flags, u32 access, u32 share) {
    std::lock_guard lk(oplock_mutex());
    auto& all = requests();
    auto it = std::find_if(all.begin(), all.end(), [&](auto& r) { return r.id == id; });
    if (it != all.end()) finish(it, st::SUCCESS, to, flags, access, share);
}

void oplock_break(const struct stat& sb, const File* by, OplockBreak why, u32 access, u32 share) {
    if (!oplocks_exist()) return;
    const bool handles = why != OplockBreak::Contents;
    struct Holder {
        i32 host_pid;
        u64 id;
        u32 level;
    };
    std::vector<Holder> tell;
    {
        ke::Guard g;
        for (Grant& x : table().grants) {
            if (!others(x, sb, by) || x.due || (handles && !(x.level & H))) continue;
            tell.push_back({x.host_pid, x.id, x.level});
            if (x.level & H) x.due = true;
            else give_back(x);
        }
    }
    for (const Holder& h : tell) {
        const bool modes = why == OplockBreak::HandlesForOpen;
        const u32 to = handles ? R : 0, flags = (h.level & H ? kAnswerDue : 0) | (modes ? kModes : 0);
        const u32 a = modes ? specific(access) : 0, sh = modes ? share : 0;
        if (h.host_pid == getpid()) {
            oplock_ended(h.id, to, flags, a, sh);
            continue;
        }
        ke::Message q, answer;
        q.op = RpcOp::OplockBreak;
        q.a[0] = h.id, q.a[1] = to, q.a[2] = flags, q.a[3] = a, q.a[4] = sh;
        if (ke::call(h.host_pid, q, answer)) continue;
        PN_INFO("[oplock] process %d does not hear of its lock", h.host_pid);
    }
}

void oplock_wait(const struct stat& sb, const File* by, Thread* th) {
    if (!oplocks_exist()) return;
    auto due = [&] {
        ke::Guard g;
        bool any = false;
        for (Grant& x : table().grants) {
            if (!x.due || !others(x, sb, by)) continue;
            if (win32k::process_alive(static_cast<u32>(x.host_pid) * 8)) any = true;
            else give_back(x);  // it ended without closing the file, and has done so only now
        }
        return any;
    };
    std::unique_lock lk(wait_mutex());
    Waiter waiter;
    while (!(th && th->ending) && due()) {
        const auto look = std::chrono::steady_clock::now() + std::chrono::milliseconds(100);
        waiter.wait(lk, &look);
    }
}

NTSTATUS oplock_request(Call& c, const std::shared_ptr<File>& f) {
    if (c.arg32(5) != 0x90240) return kNotGranted;  // the older kinds
    if (!c.arg(6) || !c.arg(8) || c.arg32(7) < sizeof(Input) || c.arg32(9) < sizeof(Output)) return st::BUFFER_TOO_SMALL;
    const Input in = *gp<Input>(c.arg(6));
    if ((in.level & ~(R | H | W)) || (in.level && !(in.level & R)) || !(in.flags & (kAsks | kAnswers))) return st::INVALID_PARAMETER;
    const bool answers = !(in.flags & kAsks);
    if (!in.level && !answers) {
        complete_io(c, c.arg(1), c.arg(4), st::SUCCESS, 0);
        return st::SUCCESS;
    }
    if (f->synchronous() || f->directory || (in.level & W)) return kNotGranted;
    if (!answers && file_is_locked(f->fd)) return kNotGranted;

    Request r;
    NTSTATUS s;
    if (c.arg(1) && !(r.event = ref_as<Event>(c.arg(1), ObjType::Event, s))) return s;
    r.file = f.get();
    r.level = in.level;
    if (c.th) r.thread = std::static_pointer_cast<Thread>(c.th->shared_from_this());
    r.apc = c.arg(2);
    r.context = c.arg(3);
    r.iosb.at = c.arg(4);
    r.iosb.pend();
    r.out = c.arg(8);
    struct stat sb;
    if (fstat(f->fd, &sb) != 0) return errno_status(errno);

    Table& t = table();
    f->had_oplock = true;
    std::unique_lock lk(oplock_mutex());  // who breaks the lock at once finds the request
    {
        ke::Guard g;
        Grant* mine = grant_of(*f);
        if (answers) {
            if (!mine || !mine->due) return kInvalidProtocol;
            if (!in.level) give_back(*mine);
        } else if (mine) {  // it may ask for more than it has
            if (mine->due || (mine->level & ~in.level)) return kNotGranted;
        } else {
            for (Grant& x : t.grants)
                if (!x.id) {
                    mine = &x;
                    break;
                }
            if (!mine) return kNotGranted;
            t.used.fetch_add(1);
        }
        if (in.level) {
            r.id = ++t.last;
            *mine = {r.id, static_cast<u64>(sb.st_dev), static_cast<u64>(sb.st_ino), getpid(), reinterpret_cast<u64>(f.get()), in.level, false};
        }
    }
    if (in.level) {
        if (auto before = request_of(*f); before != requests().end()) finish(before, kSwitched, in.level);
        std::lock_guard lk2(wait_mutex());
        r.port = f->port;
        r.port_key = f->port_key;
        if (r.event) r.event->set(false);
        f->io_done = false;
        requests().push_back(std::move(r));
    }
    lk.unlock();
    if (answers) answered();
    if (in.level) return st::PENDING;
    complete_io(c, c.arg(1), c.arg(4), st::SUCCESS, 0);
    return st::SUCCESS;
}

bool oplock_cancel(File& f, u64 iosb, Thread* th, bool closing) {
    if (!f.had_oplock) return false;
    bool any = false, gone = false;
    {
        std::lock_guard lk(oplock_mutex());
        auto it = request_of(f);
        if (it != requests().end() && !(iosb && it->iosb.at != iosb) && !(th && it->thread.lock().get() != th)) any = true;
        if (any || closing) {
            ke::Guard g;
            if (Grant* mine = grant_of(f)) {
                give_back(*mine);
                gone = true;
            }
        }
        if (any) finish(it, closing ? kHandleClosed : kCancelled, 0);
    }
    if (gone) answered();
    return any;
}

void oplock_process_gone(i32 host_pid) {
    if (!oplocks_exist()) return;
    bool any = false;
    for (Grant& g : table().grants)
        if (g.id && g.host_pid == host_pid) {
            give_back(g);
            any = true;
        }
    if (any) ke::wake_holders(~0ull);
}

}  // namespace pn
