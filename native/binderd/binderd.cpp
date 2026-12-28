// SPDX-License-Identifier: GPL-2.0-or-later
//
// binderd — RetroBox 的使用者空間 binder 驅動。
//
// 客體（在 qemu-user 裡執行的 Android 行程）打開 /dev/binder 時，引擎中的
// shim（engine/senses/src/guest_binder.c）會改走 Unix socket 連到本程式。
// 本程式依照 Linux kernel binder 驅動的語意，實作節點、參照、交易堆疊、
// oneway 序列化、death notification、fd 傳遞與 looper 產生要求。
//
// 線路協定（sb_*）定義於 binder_proto.h（來自 SENSES，GPL-2.0-or-later）。
//
// 單執行緒事件迴圈，不需要鎖。

#define _Static_assert static_assert
#include "binder_proto.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>

#include <algorithm>
#include <deque>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

namespace {

constexpr uint32_t kMaxMsg = 4 * 1024 * 1024;
constexpr int64_t kAsyncTimeoutMs = 5000;

int g_verbose = 0;

// 客體是 64 位元（Android 8.0 arm64）時 flat_binder_object 的佈局不同:
// binder/cookie 欄位在偏移 8、16 各佔 8 位元組（整物件 24 位元組）;
// 32 位元客體則在偏移 8、12 各佔 4 位元組（16 位元組）。線路協定（sb_*）
// 兩種客體相同，只有交易資料裡的物件佈局不同，故在啟動時以 --binder64 選擇。
bool g_binder64 = false;
size_t flat_size() { return g_binder64 ? 24 : 16; }
uint64_t flat_ptr(const uint8_t* fo) {  // binder 或 handle 所在的聯合欄位
    if (g_binder64) { uint64_t v; memcpy(&v, fo + 8, 8); return v; }
    uint32_t v; memcpy(&v, fo + 8, 4); return v;
}
uint64_t flat_cookie(const uint8_t* fo) {
    if (g_binder64) { uint64_t v; memcpy(&v, fo + 16, 8); return v; }
    uint32_t v; memcpy(&v, fo + 12, 4); return v;
}
void flat_put_ptr(uint8_t* fo, uint64_t v) {
    if (g_binder64) memcpy(fo + 8, &v, 8); else { uint32_t x = (uint32_t)v; memcpy(fo + 8, &x, 4); }
}
void flat_put_cookie(uint8_t* fo, uint64_t v) {
    if (g_binder64) memcpy(fo + 16, &v, 8); else { uint32_t x = (uint32_t)v; memcpy(fo + 12, &x, 4); }
}
// ★ RetroBox: BINDER_TYPE_PTR = binder_buffer_object（64-bit 40B 家長：
// type,flags,buffer,length,parent,parent_offset 各 u64；32-bit 24B）。
// T_FDA = binder_fd_array_object（64-bit 32B / 32-bit 20B）。
size_t ptr_size() { return g_binder64 ? 40 : 24; }
size_t fda_size() { return g_binder64 ? 32 : 20; }
uint64_t ptr_flags(const uint8_t* fo) { uint32_t v; memcpy(&v, fo + 4, 4); return v; }
uint64_t ptr_buffer(const uint8_t* fo) { return flat_ptr(fo); }
uint64_t ptr_length(const uint8_t* fo) {
    if (g_binder64) { uint64_t v; memcpy(&v, fo + 16, 8); return v; }
    uint32_t v; memcpy(&v, fo + 16, 4); return v;
}
uint64_t ptr_parent(const uint8_t* fo) {
    if (g_binder64) { uint64_t v; memcpy(&v, fo + 24, 8); return v; }
    uint32_t v; memcpy(&v, fo + 20, 4); return v;
}
uint64_t ptr_parent_offset(const uint8_t* fo) {
    if (g_binder64) { uint64_t v; memcpy(&v, fo + 32, 8); return v; }
    uint32_t v; memcpy(&v, fo + 24, 4); return v;
}
uint64_t fda_num_fds(const uint8_t* fo) {
    if (g_binder64) { uint64_t v; memcpy(&v, fo + 8, 8); return v; }
    uint32_t v; memcpy(&v, fo + 8, 4); return v;
}
uint64_t fda_parent(const uint8_t* fo) {
    if (g_binder64) { uint64_t v; memcpy(&v, fo + 16, 8); return v; }
    uint32_t v; memcpy(&v, fo + 12, 4); return v;
}
uint64_t fda_parent_offset(const uint8_t* fo) {
    if (g_binder64) { uint64_t v; memcpy(&v, fo + 24, 8); return v; }
    uint32_t v; memcpy(&v, fo + 16, 4); return v;
}
uint64_t align8u(uint64_t v) { return (v + 7) & ~(uint64_t)7; }

int64_t now_ms() {
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return int64_t(ts.tv_sec) * 1000 + ts.tv_nsec / 1000000;
}

void logf(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
void logf(const char* fmt, ...) {
    int64_t t = now_ms();
    fprintf(stderr, "[binderd %lld.%03lld] ", (long long)(t / 1000 % 100000),
            (long long)(t % 1000));
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
}
#define VLOG(...) do { if (g_verbose) logf(__VA_ARGS__); } while (0)

// 崩潰入誌（diag 20261227-1722：binderd 139、log 只有啟動 4 行，
// 死在哪一格無從判）。只用 write() 寫一行再以原信號退出，不改
// 退出碼形狀（139 仍是 139），下一場至少分得清是段錯誤還是 abort。
// 最後一筆交易（diag 20261227-1802：fatal signal 11 但不知道死在
// 哪筆交易）。do_transaction/translate 進門就更新，崩潰時一併印出。
volatile int g_last_pid = 0;
volatile unsigned g_last_code = 0, g_last_channel = 0, g_last_handle = 0;
volatile size_t g_last_dsize = 0, g_last_osize = 0, g_last_esize = 0;
volatile int g_last_reply = 0;
const char* volatile g_last_stage = "init";

void fatal_signal(int sig, siginfo_t* info, void* uc) {
    const char* name = sig == SIGSEGV ? "SIGSEGV" : sig == SIGABRT ? "SIGABRT" : sig == SIGSYS ? "SIGSYS" : "SIGBUS";
    unsigned long pc = 0;
    if (uc) {
#if defined(__aarch64__)
        pc = (unsigned long)((ucontext_t*)uc)->uc_mcontext.pc;
#elif defined(__x86_64__)
        pc = (unsigned long)((ucontext_t*)uc)->uc_mcontext.gregs[REG_RIP];
#elif defined(__arm__)
        pc = (unsigned long)((ucontext_t*)uc)->uc_mcontext.arm_pc;
#endif
    }
    char buf[320];
    int n = snprintf(buf, sizeof buf,
        "[binderd] fatal signal %d (%s) pc=%#lx fault=%p stage=%s "
        "last pid=%d code=%u channel=%u handle=%u reply=%d "
        "dsize=%zu osize=%zu esize=%zu\n",
        sig, name, pc, info ? info->si_addr : nullptr, g_last_stage,
        g_last_pid, g_last_code, g_last_channel, g_last_handle,
        g_last_reply, g_last_dsize, g_last_osize, g_last_esize);
    if (n > 0) { ssize_t r = write(2, buf, size_t(n)); (void)r; }
    signal(sig, SIG_DFL);
    raise(sig);
    _exit(128 + sig);
}

struct Proc;
struct Thread;
struct Node;
struct Conn;

// 一筆進行中的同步交易（對應 kernel 的 binder_transaction）。
struct Txn {
    Thread* from = nullptr;               // 呼叫端；呼叫端死亡後為 null
    std::shared_ptr<Txn> from_parent;     // 呼叫端的前一層堆疊
    Thread* to_thread = nullptr;          // 實際處理的執行緒
    std::shared_ptr<Txn> to_parent;       // 處理端的前一層堆疊
    Node* node = nullptr;                 // 目標節點（持有中）
};
using TxnPtr = std::shared_ptr<Txn>;

// 待送給某個行程或執行緒的一則訊息。
struct Work {
    uint16_t type = 0;
    int channel = -1;                     // 交易的 channel（-1 = 任意執行緒可送）
    std::vector<uint8_t> body;
    std::vector<int> fds;                 // 本物件擁有
    TxnPtr txn;                           // 同步交易
    Node* oneway = nullptr;               // oneway 交易的目標節點
    uint64_t cookie = 0;                  // DEAD_BINDER 用
    ~Work() {
        for (int fd : fds) close(fd);
    }
};
using WorkPtr = std::unique_ptr<Work>;

struct Ref;

struct Node {
    uint64_t id = 0;
    Proc* owner = nullptr;                // null 表示擁有者已死亡
    uint64_t ptr = 0, cookie = 0;
    int strong_refs = 0;                  // strong>0 的參照數
    int home_strong = 0, home_weak = 0;   // 「回家」物件在擁有者 buffer 中
    int txn_hold = 0;                     // 尚未完成的交易
    bool has_strong = false, has_weak = false;
    bool pending_strong = false, pending_weak = false;
    std::set<Ref*> refs;
    bool async_busy = false;
    int64_t async_since = 0;              // 0 表示尚未投遞
    std::deque<WorkPtr> async_q;
};

struct Ref {
    Proc* proc = nullptr;
    Node* node = nullptr;
    uint32_t desc = 0;
    int strong = 0, weak = 0;
    bool death = false;
    uint64_t death_cookie = 0;
};

struct Thread {
    Proc* proc = nullptr;
    Conn* conn = nullptr;
    uint32_t channel = 0;                 // 本執行緒連線的 channel（hello 告知）
    uint32_t tid = 0;
    int credits = 0;                      // SB_WAIT 尚未回覆的數量
    bool looper = false;
    uint32_t seq = 0;
    std::deque<WorkPtr> todo;
    TxnPtr stack;
    Node* async_node = nullptr;           // 目前手上的 oneway
};

struct Proc {
    int pid = 0;
    uint32_t uid = 0, gid = 0;
    std::set<Thread*> threads;
    Conn* pump = nullptr;                 // 喚醒 poll() 用的連線
    bool pump_signaled = false;
    std::deque<WorkPtr> todo;
    std::map<uint64_t, Node*> nodes;      // ptr -> 自己的節點
    std::map<uint32_t, Ref*> refs;        // handle -> 參照
    std::map<Node*, Ref*> ref_by_node;
    uint32_t max_threads = 0, requested = 0, started = 0;
};

struct Out {
    std::vector<uint8_t> data;
    size_t off = 0;
    std::vector<int> fds;                 // 傳送後關閉
    ~Out() {
        for (int fd : fds) close(fd);
    }
};

struct Conn {
    int fd = -1;
    int peer_pid = 0;   // ★ RetroBox: SO_PEERCRED 的真 pid
    std::vector<uint8_t> in;
    std::deque<int> in_fds;
    std::deque<std::unique_ptr<Out>> out;
    Proc* proc = nullptr;
    Thread* thread = nullptr;
    bool is_pump = false;
    bool closed = false;
    bool want_out = false;
    ~Conn() {
        for (int f : in_fds) close(f);
        if (fd >= 0) close(fd);
    }
};

int g_epoll = -1;
int g_listen = -1;
std::map<int, Conn*> g_conns;
std::map<int, Proc*> g_procs;
std::set<Node*> g_nodes;
std::set<Node*> g_dirty;                  // 迴圈尾端重新評估參照
std::vector<Conn*> g_graveyard;
Node* g_ctx_mgr[3] = {nullptr, nullptr, nullptr};  // ★ RetroBox: binder/hwbinder/vndbinder 各一
Thread* g_ctx_mgr_thr[3] = {nullptr, nullptr, nullptr};  // ★ RetroBox: 註冊者執行緒,死亡時清名額
uint64_t g_next_node_id = 1;
volatile sig_atomic_t g_dump = 0;

void deliver(Thread* th);
void wake_proc(Proc* p);
void destroy_proc(Proc* p);
void release_thread(Thread* th);
void close_conn(Conn* c);
void on_readable(Conn* c);

// ---------------------------------------------------------------- 輸出

void set_want_out(Conn* c, bool want) {
    if (c->want_out == want) return;
    c->want_out = want;
    epoll_event ev{};
    ev.events = static_cast<uint32_t>(EPOLLIN) | (want ? static_cast<uint32_t>(EPOLLOUT) : 0u);
    ev.data.fd = c->fd;
    epoll_ctl(g_epoll, EPOLL_CTL_MOD, c->fd, &ev);
}

void flush(Conn* c) {
    while (!c->closed && !c->out.empty()) {
        Out& o = *c->out.front();
        iovec iov{o.data.data() + o.off, o.data.size() - o.off};
        msghdr m{};
        m.msg_iov = &iov;
        m.msg_iovlen = 1;
        char cbuf[CMSG_SPACE(sizeof(int) * SB_MAXFDS)];
        if (o.off == 0 && !o.fds.empty()) {
            memset(cbuf, 0, sizeof cbuf);
            m.msg_control = cbuf;
            m.msg_controllen = CMSG_SPACE(sizeof(int) * o.fds.size());
            cmsghdr* cm = CMSG_FIRSTHDR(&m);
            cm->cmsg_level = SOL_SOCKET;
            cm->cmsg_type = SCM_RIGHTS;
            cm->cmsg_len = CMSG_LEN(sizeof(int) * o.fds.size());
            memcpy(CMSG_DATA(cm), o.fds.data(), sizeof(int) * o.fds.size());
        }
        ssize_t n = sendmsg(c->fd, &m, MSG_NOSIGNAL | MSG_DONTWAIT);
        if (n < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                set_want_out(c, true);
                return;
            }
            VLOG("send 失敗 fd=%d: %s", c->fd, strerror(errno));
            c->out.clear();
            return;   // EOF 會由讀取端處理
        }
        o.off += size_t(n);
        if (o.off >= o.data.size()) c->out.pop_front();
    }
    set_want_out(c, false);
}

void send_raw(Conn* c, uint16_t type, uint32_t seq, uint32_t flags,
              const void* body, size_t blen, std::vector<int>* fds) {
    if (!c || c->closed) return;
    auto o = std::make_unique<Out>();
    sb_hdr h{};
    h.len = uint32_t(sizeof h + blen);
    h.type = type;
    h.nfds = fds ? uint16_t(fds->size()) : 0;
    h.tid = seq;
    h.flags = SB_F_MAGIC | flags;
    o->data.resize(h.len);
    memcpy(o->data.data(), &h, sizeof h);
    if (blen) memcpy(o->data.data() + sizeof h, body, blen);
    if (fds) o->fds.swap(*fds);
    c->out.push_back(std::move(o));
    flush(c);
}

void send_thread(Thread* th, uint16_t type, const void* body, size_t blen,
                 std::vector<int>* fds = nullptr) {
    if (!th || !th->proc) return;
    bool more = !th->todo.empty() || !th->proc->todo.empty();
    send_raw(th->conn, type, ++th->seq, more ? SB_F_MORE : 0, body, blen, fds);
}

// ---------------------------------------------------------------- 佇列

WorkPtr make_work(uint16_t type) {
    auto w = std::make_unique<Work>();
    w->type = type;
    return w;
}

WorkPtr make_u64_work(uint16_t type, uint64_t v) {
    auto w = make_work(type);
    w->body.resize(8);
    memcpy(w->body.data(), &v, 8);
    w->cookie = v;
    return w;
}

void queue_thread(Thread* th, WorkPtr w) {
    if (!th || !w) return;
    th->todo.push_back(std::move(w));
    deliver(th);
}

void queue_proc(Proc* p, WorkPtr w) {
    if (!p || !w) return;
    p->todo.push_back(std::move(w));
    wake_proc(p);
}

bool idle_for_proc_work(const Thread* th) {
    return th->credits > 0 && th->todo.empty() && !th->stack;
}

void wake_proc(Proc* p) {
    if (!p || p->todo.empty()) return;
    // ★ RetroBox: 交易只能由同 channel 的執行緒取走。ch0 交易被 HwBinder
    // 執行緒取走會進 libhwbinder executeCommand 並對 binder 物件呼叫
    // queryLocalInterface slot 而 SEGV（SF 被 BootAnimation 連線時 crash）。
    int want = -1;
    for (auto& w : p->todo)
        if (w->channel >= 0) { want = w->channel; break; }
    Thread* pick = nullptr;
    for (Thread* t : p->threads) {
        if (!idle_for_proc_work(t)) continue;
        if (want >= 0 && (int)t->channel != want) continue;
        if (!pick || (t->looper && !pick->looper)) pick = t;
    }
    if (pick) {
        deliver(pick);
        return;
    }
    if (p->pump && !p->pump_signaled) {
        p->pump_signaled = true;
        send_raw(p->pump, SB_R_OK, 0, 0, nullptr, 0, nullptr);
    }
}

bool should_spawn(Thread* th) {
    Proc* p = th->proc;
    if (!th->looper || p->requested || p->started >= p->max_threads) return false;
    for (Thread* t : p->threads)
        if (t != th && t->channel == th->channel && idle_for_proc_work(t)) return false;
    return true;
}

void deliver(Thread* th) {
    if (!th || !th->proc) return;
    g_last_stage = "deliver";
    Proc* p = th->proc;
    while (th->credits > 0 && th->conn && !th->conn->closed) {
        WorkPtr w;
        bool from_proc = false;
        if (!th->todo.empty()) {
            w = std::move(th->todo.front());
            th->todo.pop_front();
        } else if (!th->stack && !p->todo.empty()) {
            // ★ RetroBox: 只取 channel 相符（或任意）的第一筆行程佇列工作，
            // 避免跨 channel 誤投遞（見 wake_proc 註解）。
            int idx = -1;
            for (int i = 0; i < (int)p->todo.size(); i++) {
                int ch = p->todo[i]->channel;
                if (ch < 0 || ch == (int)th->channel) { idx = i; break; }
            }
            if (idx < 0) return;
            w = std::move(p->todo[idx]);
            p->todo.erase(p->todo.begin() + idx);
            from_proc = true;
        } else {
            return;
        }
        // 在把交易交給最後一個閒置執行緒之前，先要求行程再開一個 looper。
        if (w->type == SB_R_TRANSACTION && should_spawn(th)) {
            if (from_proc) p->todo.push_front(std::move(w));
            else th->todo.push_front(std::move(w));
            p->requested++;
            th->credits--;
            send_thread(th, SB_R_SPAWN, nullptr, 0);
            continue;
        }
        if (w->txn) {
            w->txn->to_thread = th;
            w->txn->to_parent = th->stack;
            th->stack = w->txn;
        }
        if (w->oneway) {
            th->async_node = w->oneway;
            w->oneway->async_since = now_ms();
        }
        th->credits--;
        send_thread(th, w->type, w->body.data(), w->body.size(), &w->fds);
    }
}

// ---------------------------------------------------------------- 節點與參照

void delete_node(Node* n) {
    g_nodes.erase(n);
    g_dirty.erase(n);
    for (int c = 0; c < 3; c++)
        if (g_ctx_mgr[c] == n) { g_ctx_mgr[c] = nullptr; g_ctx_mgr_thr[c] = nullptr; }
    delete n;
}

void emit_ref_cmd(Node* n, Thread* prefer, uint32_t op) {
    if (!n || !n->owner) return;
    sb_ptr_cookie pc{};
    pc.op = op;
    pc.ptr = n->ptr;
    pc.cookie = n->cookie;
    auto w = make_work(SB_R_REF);
    w->body.assign(reinterpret_cast<uint8_t*>(&pc),
                   reinterpret_cast<uint8_t*>(&pc) + sizeof pc);
    if (prefer && prefer->proc == n->owner)
        queue_thread(prefer, std::move(w));
    else
        queue_proc(n->owner, std::move(w));
}

bool node_strong(const Node* n) {
    return n->strong_refs > 0 || n->home_strong > 0 || n->txn_hold > 0;
}

bool node_weak(const Node* n) {
    return !n->refs.empty() || n->home_weak > 0 || node_strong(n);
}

// 只處理「增加」方向：必須在 ACK 之前送到，所以立即執行。
void node_acquire(Node* n, Thread* prefer) {
    if (!n || !n->owner) return;
    if (node_weak(n) && !n->has_weak) {
        n->has_weak = n->pending_weak = true;
        emit_ref_cmd(n, prefer, SB_REF_INCREFS);
    }
    if (node_strong(n) && !n->has_strong) {
        n->has_strong = n->pending_strong = true;
        emit_ref_cmd(n, prefer, SB_REF_ACQUIRE);
    }
}

// 迴圈尾端統一處理「減少」方向，避免跨連線的到達順序造成暫時歸零。
void node_update(Node* n) {
    if (!n) return;
    g_last_stage = "node_update";
    if (!n->owner) {
        if (n->refs.empty() && n->txn_hold == 0) delete_node(n);
        return;
    }
    node_acquire(n, nullptr);
    if (n == g_ctx_mgr[0] || n == g_ctx_mgr[1] || n == g_ctx_mgr[2]) return;  // ★ RetroBox
    if (!n->owner) return;  // 擁有者已死、參照未清完：不送 release、不刪
    bool strong = node_strong(n), weak = node_weak(n);
    if (!strong && n->has_strong && !n->pending_strong) {
        n->has_strong = false;
        emit_ref_cmd(n, nullptr, SB_REF_RELEASE);
    }
    if (!weak && n->has_weak && !n->pending_weak && !n->pending_strong) {
        n->has_weak = false;
        emit_ref_cmd(n, nullptr, SB_REF_DECREFS);
    }
    if (!weak && !n->has_weak && !n->has_strong) {
        n->owner->nodes.erase(n->ptr);
        delete_node(n);
    }
}

Node* new_node(Proc* owner, uint64_t ptr, uint64_t cookie) {
    Node* n = new Node;
    n->id = g_next_node_id++;
    n->owner = owner;
    n->ptr = ptr;
    n->cookie = cookie;
    owner->nodes[ptr] = n;
    g_nodes.insert(n);
    return n;
}

Ref* ref_for_node(Proc* p, Node* n) {
    auto it = p->ref_by_node.find(n);
    if (it != p->ref_by_node.end()) return it->second;
    uint32_t desc = 0;
    if (n != g_ctx_mgr[0] && n != g_ctx_mgr[1] && n != g_ctx_mgr[2]) {  // ★ RetroBox
        desc = 1;
        for (auto& kv : p->refs) {
            if (kv.first < desc) continue;
            if (kv.first > desc) break;
            desc++;
        }
    }
    Ref* r = new Ref;
    r->proc = p;
    r->node = n;
    r->desc = desc;
    p->refs[desc] = r;
    p->ref_by_node[n] = r;
    n->refs.insert(r);
    return r;
}

Ref* lookup_ref(Proc* p, uint32_t handle) {
    auto it = p->refs.find(handle);
    return it == p->refs.end() ? nullptr : it->second;
}

void delete_ref(Ref* r) {
    Node* n = r->node;
    if (r->strong > 0) n->strong_refs--;
    n->refs.erase(r);
    r->proc->refs.erase(r->desc);
    r->proc->ref_by_node.erase(n);
    delete r;
    g_dirty.insert(n);
}

void ref_inc(Ref* r, bool strong) {
    if (strong) {
        if (r->strong++ == 0) r->node->strong_refs++;
    } else {
        r->weak++;
    }
    g_dirty.insert(r->node);
}

void ref_dec(Ref* r, bool strong) {
    if (strong) {
        if (r->strong > 0 && --r->strong == 0) r->node->strong_refs--;
    } else if (r->weak > 0) {
        r->weak--;
    }
    g_dirty.insert(r->node);
    if (r->strong == 0 && r->weak == 0) delete_ref(r);
}

// ---------------------------------------------------------------- oneway 與失敗回覆

void release_async(Node* n) {
    if (!n->async_busy) return;
    n->txn_hold--;
    g_dirty.insert(n);
    n->async_since = 0;
    if (!n->async_q.empty() && n->owner) {
        WorkPtr w = std::move(n->async_q.front());
        n->async_q.pop_front();
        queue_proc(n->owner, std::move(w));
    } else {
        n->async_busy = false;
    }
}

void txn_done(const TxnPtr& t) {
    if (t->node) {
        t->node->txn_hold--;
        g_dirty.insert(t->node);
        t->node = nullptr;
    }
}

// 同步呼叫失敗：沿呼叫鏈把錯誤交給仍存活的呼叫端（kernel 的 binder_send_failed_reply）。
void send_failed_reply(TxnPtr t, uint16_t type) {
    while (t) {
        txn_done(t);
        Thread* target = t->from;
        if (target) {
            t->from = nullptr;
            if (target->stack == t) target->stack = t->from_parent;
            queue_thread(target, make_work(type));
            return;
        }
        t = t->from_parent;
    }
}

// ---------------------------------------------------------------- 除錯用

std::string u16_string(const uint8_t* d, size_t len, size_t* off) {
    if (*off + 4 > len) return "";
    uint32_t n;
    memcpy(&n, d + *off, 4);
    *off += 4;
    if (n > 512 || *off + (n + 1) * 2 > len) return "";
    std::string s;
    for (uint32_t i = 0; i < n; i++) {
        uint16_t c;
        memcpy(&c, d + *off + i * 2, 2);
        s += (c >= 32 && c < 127) ? char(c) : '?';
    }
    *off += ((n + 1) * 2 + 3) & ~size_t(3);
    return s;
}

std::string describe(const uint8_t* data, size_t len, uint32_t code) {
    size_t off = 4;   // strict mode policy
    std::string iface = u16_string(data, len, &off);
    if (iface == "android.os.IServiceManager" && code >= 1 && code <= 3) {
        std::string name = u16_string(data, len, &off);
        return iface + (code == 3 ? " addService " : " get/check ") + name;
    }
    return iface;
}

// ---------------------------------------------------------------- 交易

struct Undo {
    Ref* ref = nullptr;
    bool strong = false;
    Node* home = nullptr;
};

// 把寄件端行程中的物件翻譯成收件端行程的物件（就地改寫 data）。
bool translate(Proc* from, Thread* thread, Proc* to, uint8_t* data, size_t dsize,
               const uint64_t* offs, size_t noff, size_t nfds_in,
               std::vector<Undo>* undo, uint64_t* extra_checked_out,
               uint64_t* fd_expect_out) {
    g_last_stage = "translate";
    /* 入口校驗（diag 20261227-1830：fatal pc 在 translate 段、
     * fault=0x18 空指標加偏移、最後交易 code 是合法 PING
     * 0x5f504e47 且 dsize/osize/esize 全 0）。全零交易本身合法，
     * 崩的是解參照了空的 from/to/node；進門先擋，壞交易回
     * FAILED 不崩 daemon。 */
    if (!from || !to || !undo || (dsize && !data) || (noff && !offs)) {
        logf("translate 入口空指標 from=%p to=%p dsize=%zu noff=%zu",
             (void*)from, (void*)to, dsize, noff);
        return false;
    }
    uint32_t fd_index = 0;
    uint64_t extra_checked = 0;  // ★ PTR payloads 總長（pad8），與 extra_size 對帳
    uint64_t fd_expect = 0;      // ★ FD + FDA 預期 fd 數，與 SCM_RIGHTS 對帳
    uint64_t prev_end = 0;
    for (size_t i = 0; i < noff; i++) {
        uint64_t off;
        memcpy(&off, offs + i, 8);
        if ((off & 3) || off > dsize || dsize - off < flat_size()) {
            logf("pid %d: 物件偏移錯誤 %llu/%zu (idx %zu)", from->pid,
                 (unsigned long long)off, dsize, i);
            return false;
        }
        // 偏移必須遞增且不重疊（kernel binder 同形狀）：壞偏移
        // （diag 20261227-1722 的 ASCII 形狀 0x616c632f00000001）
        // 或重複偏移會讓同一物件被翻譯兩次、型別被改寫後再誤讀，
        // 拒收整筆交易回 FAILED，不讓 daemon 跟著崩（139）。
        if (off < prev_end) {
            logf("pid %d: 物件偏移重疊/亂序 %llu < %llu (idx %zu)", from->pid,
                 (unsigned long long)off, (unsigned long long)prev_end, i);
            return false;
        }
        // 直接改交易資料裡的原始位元組（不經主機端的 struct,位元數由 --binder64 決定）。
        uint8_t* fo = data + off;
        uint32_t type;
        memcpy(&type, fo, 4);
        size_t obj_size = type == BINDER_TYPE_PTR ? ptr_size()
                        : type == BINDER_TYPE_FDA ? fda_size() : flat_size();
        if (dsize - off < obj_size) {
            logf("pid %d: 物件過短 type=%#x (idx %zu)", from->pid, type, i);
            return false;
        }
        prev_end = off + obj_size;
        auto put_type = [&](uint32_t t) { memcpy(fo, &t, 4); };
        switch (type) {
        case BINDER_TYPE_BINDER:
        case BINDER_TYPE_WEAK_BINDER: {
            bool strong = type == BINDER_TYPE_BINDER;
            uint64_t ptr = flat_ptr(fo), cookie = flat_cookie(fo);
            auto it = from->nodes.find(ptr);
            Node* n = it != from->nodes.end() ? it->second
                                              : new_node(from, ptr, cookie);
            if (n->cookie != cookie) {
                logf("pid %d: 節點 %#llx cookie 不符", from->pid, (unsigned long long)ptr);
                return false;
            }
            if (to == from) break;
            Ref* r = ref_for_node(to, n);
            ref_inc(r, strong);
            undo->push_back({r, strong, nullptr});
            put_type(strong ? BINDER_TYPE_HANDLE : BINDER_TYPE_WEAK_HANDLE);
            flat_put_ptr(fo, r->desc);
            flat_put_cookie(fo, 0);
            node_acquire(n, thread);
            break;
        }
        case BINDER_TYPE_HANDLE:
        case BINDER_TYPE_WEAK_HANDLE: {
            bool strong = type == BINDER_TYPE_HANDLE;
            uint32_t handle = (uint32_t)flat_ptr(fo);
            Ref* src = lookup_ref(from, handle);
            if (!src) {
                logf("pid %d: 傳送不存在的 handle %u", from->pid, handle);
                return false;
            }
            Node* n = src->node;
            if (!n) {
                logf("pid %d: handle %u 的節點已消失", from->pid, handle);
                return false;
            }
            if (n->owner == to) {
                put_type(strong ? BINDER_TYPE_BINDER : BINDER_TYPE_WEAK_BINDER);
                flat_put_ptr(fo, n->ptr);
                flat_put_cookie(fo, n->cookie);
                (strong ? n->home_strong : n->home_weak)++;
                undo->push_back({nullptr, strong, n});
                node_acquire(n, nullptr);
            } else {
                Ref* r = ref_for_node(to, n);
                ref_inc(r, strong);
                undo->push_back({r, strong, nullptr});
                flat_put_ptr(fo, r->desc);
                flat_put_cookie(fo, 0);
                node_acquire(n, nullptr);
            }
            break;
        }
        case BINDER_TYPE_PTR: {
            // ★ RetroBox: 40B binder_buffer_object + extra payload（見 sb_txn）。
            // 本端只驗證結構；重定位由兩端 shim 做（kernel binder_defer_copy 語意）。
            size_t ps = ptr_size();
            if (dsize - off < ps) {
                logf("pid %d: PTR 物件過短 (idx %zu)", from->pid, i);
                return false;
            }
            static int ptrlog;
            if (ptrlog < 12) {
                ptrlog++;
                logf("PTR pid %d buffer=%#llx len=%llu flags=%llu parent=%llu poff=%llu",
                     from->pid,
                     (unsigned long long)ptr_buffer(fo),
                     (unsigned long long)ptr_length(fo),
                     (unsigned long long)ptr_flags(fo),
                     (unsigned long long)ptr_parent(fo),
                     (unsigned long long)ptr_parent_offset(fo));
            }
            if (ptr_length(fo) > kMaxMsg) {
                logf("pid %d: PTR 長度異常 len=%llu (idx %zu)", from->pid,
                     (unsigned long long)ptr_length(fo), i);
                return false;
            }
            /* ★ kernel 語意:parent/parent_offset 只有 HAS_PARENT 時才有意義。
             * libhwbinder 無 parent 時根本不初始化這兩個欄位 (diag8new4:
             * parent=0xdde4b8084d6e70aa 隨機垃圾、poff=0x201164f000 殘留
             * 指標),核心 binder_validate_object 照樣放行。舊驗證無條件
             * 用 poff>kMaxMsg 擋,167 筆合法交易 (allocator 註冊等) 全滅。 */
            if (ptr_flags(fo) & BINDER_BUFFER_FLAG_HAS_PARENT) {
                uint64_t par = ptr_parent(fo), poff = ptr_parent_offset(fo);
                bool ok = par < i;
                uint64_t par_len = 0;
                if (ok) {
                    uint64_t pofs;
                    memcpy(&pofs, offs + par, 8);
                    uint32_t ptype;
                    memcpy(&ptype, data + pofs, 4);
                    ok = ptype == BINDER_TYPE_PTR && pofs <= dsize &&
                         dsize - (size_t)pofs >= ptr_size();
                    if (ok) par_len = ptr_length(data + pofs);
                }
                if (!ok || poff > par_len) {
                    logf("pid %d: PTR parent 異常 parent=%llu poff=%llu par_len=%llu (idx %zu)",
                         from->pid, (unsigned long long)par,
                         (unsigned long long)poff, (unsigned long long)par_len, i);
                    return false;
                }
            }
            extra_checked += align8u(ptr_length(fo));
            if (extra_checked > kMaxMsg) {
                logf("pid %d: PTR payload 總長異常 (idx %zu)", from->pid, i);
                return false;
            }
            break;
        }
        case BINDER_TYPE_FDA: {
            // ★ fd 陣列物件：fd 已由 shim 收進 w->fds（數目與 FDA num_fds 之和
            // 一致才對）；只驗證父指標指向先前的 PTR 且 parent_offset 合理。
            size_t fs = fda_size();
            if (dsize - off < fs) {
                logf("pid %d: FDA 物件過短 (idx %zu)", from->pid, i);
                return false;
            }
            uint64_t par = fda_parent(fo);
            /* ★ parent 欄：sender VA（kernel send 路徑慣例，與 flat 的 VA 一致）；
             * binderd 只驗非零——索引語意由接收 shim 以 VA 對帳（見 guest_binder.c）。
             * 舊版誤以為 parent 是 index 而在此拒絕，現放行。 */
            if (!par) {
                logf("pid %d: FDA parent 為零 (idx %zu)", from->pid, i);
                return false;
            }
            (void)i;
            uint64_t pofs = fda_parent_offset(fo);
            if (pofs > kMaxMsg || fda_num_fds(fo) > nfds_in) {
                logf("pid %d: FDA 欄位異常 num=%llu poff=%llu (idx %zu)", from->pid,
                     (unsigned long long)fda_num_fds(fo),
                     (unsigned long long)pofs, i);
                return false;
            }
            if (pofs & 3) {
                logf("pid %d: FDA parent_offset 未對齊 (idx %zu)", from->pid, i);
                return false;
            }
            if (fd_index + fda_num_fds(fo) > nfds_in) {
                logf("pid %d: FDA 物件多於收到的描述符", from->pid);
                return false;
            }
            fd_index += fda_num_fds(fo);  // ★ RetroBox: SCM 依 offset 順序連續 consumption
            fd_expect += fda_num_fds(fo);
            static int fdalog;
            if (fdalog < 8) {
                fdalog++;
                logf("FDA pid %d num=%llu parent=%llu poff=%llu", from->pid,
                     (unsigned long long)fda_num_fds(fo),
                     (unsigned long long)par,
                     (unsigned long long)pofs);
            }
            break;
        }
        case BINDER_TYPE_FD:
            if (fd_index >= nfds_in) {
                logf("pid %d: fd 物件多於收到的描述符", from->pid);
                return false;
            }
            flat_put_ptr(fo, fd_index++);
            fd_expect += 1;  // ★ RetroBox: FD 物件亦消耗一枚 SCM fd，須計入對帳
            break;
        default: {
            logf("pid %d: 不支援的物件型別 %#x (idx %zu)", from->pid, type, i);
            // ★ RetroBox DEBUG: dump parcel 供分析（移除於正式版）
            {
                std::string hex;
                size_t dn = dsize < 256 ? dsize : 256;
                char tmp[16];
                for (size_t k = 0; k < dn; k += 4) {
                    uint32_t w = 0;
                    memcpy(&w, data + k, std::min<size_t>(4, dn - k));
                    snprintf(tmp, sizeof tmp, "%08x ", w);
                    hex += tmp;
                    if ((k / 4) % 8 == 7) hex += "\n            ";
                }
                logf("parcel dump:\n            %s", hex.c_str());
                logf("iface: %s", describe(data, dsize, 0).c_str());
            }
            return false;
        }
        }
    }
    if (extra_checked_out) *extra_checked_out = extra_checked;
    if (fd_expect_out) *fd_expect_out = fd_expect;
    (void)fd_expect;
    return true;
}

void undo_translation(const std::vector<Undo>& undo) {
    for (const Undo& u : undo) {
        if (u.ref) ref_dec(u.ref, u.strong);
        if (u.home) {
            (u.strong ? u.home->home_strong : u.home->home_weak)--;
            g_dirty.insert(u.home);
        }
    }
}

void ack(Thread* th) { queue_thread(th, make_work(SB_R_ACK)); }

void fail(Thread* th, uint16_t type) {
    queue_thread(th, make_work(type));
    ack(th);
}

void do_transaction(Thread* th, bool reply, const uint8_t* body, size_t blen,
                    std::vector<int>& fds) {
    Proc* p = th->proc;
    sb_txn m;
    if (blen < sizeof m) {
        logf("pid %d: 交易過短", p->pid);
        for (int f : fds) close(f);
        fail(th, SB_R_FAILED_REPLY);
        return;
    }
    memcpy(&m, body, sizeof m);
    g_last_stage = "do_transaction";
    g_last_pid = p->pid;
    g_last_code = m.code;
    g_last_channel = m.channel;
    g_last_handle = m.handle;
    g_last_reply = reply ? 1 : 0;
    g_last_dsize = size_t(m.data_size);
    g_last_osize = size_t(m.offsets_size);
    g_last_esize = size_t(m.extra_size);
    size_t dsize = size_t(m.data_size), osize = size_t(m.offsets_size);
    size_t esize = size_t(m.extra_size);
    if (dsize > kMaxMsg || osize > kMaxMsg || esize > kMaxMsg ||
        sizeof m + dsize + osize + esize != blen) {
        logf("pid %d: 交易長度不一致", p->pid);
        for (int f : fds) close(f);
        fail(th, SB_R_FAILED_REPLY);
        return;
    }
    if (esize & 7) {
        logf("pid %d: extra_size 未 pad8 (%zu)", p->pid, esize);
        for (int f : fds) close(f);
        fail(th, SB_R_FAILED_REPLY);
        return;
    }
    if (osize % 8 != 0 || m.channel >= 3 || (m.flags & ~0x1fu)) {
        logf("pid %d: 交易表頭異常 offsets=%zu channel=%u", p->pid, osize,
             (unsigned)m.channel);
        for (int f : fds) close(f);
        fail(th, SB_R_FAILED_REPLY);
        return;
    }
    g_last_stage = "do_transaction:lookup";
    bool oneway = !reply && (m.flags & TF_ONE_WAY);

    auto w = make_work(reply ? SB_R_REPLY : SB_R_TRANSACTION);
    w->channel = (int)m.channel;  // ★ RetroBox: 投遞分流（channel 已校驗 <3）
    w->fds.swap(fds);   // 之後的早退都會自動關閉

    Proc* target = nullptr;
    Thread* target_thread = nullptr;
    Node* node = nullptr;
    TxnPtr in_reply_to;

    if (reply) {
        in_reply_to = th->stack;
        if (!in_reply_to || in_reply_to->to_thread != th) {
            logf("pid %d tid %u: 沒有待回覆的交易", p->pid, th->tid);
            fail(th, SB_R_FAILED_REPLY);
            return;
        }
        th->stack = in_reply_to->to_parent;
        txn_done(in_reply_to);
        target_thread = in_reply_to->from;
        if (!target_thread) {
            fail(th, SB_R_DEAD_REPLY);
            return;
        }
        if (target_thread->stack != in_reply_to) {
            logf("pid %d: 回覆時呼叫端堆疊不符", p->pid);
            fail(th, SB_R_FAILED_REPLY);
            return;
        }
        target = target_thread->proc;
    } else {
        if (m.handle) {
            Ref* r = lookup_ref(p, m.handle);
            if (!r) {
                logf("pid %d: 呼叫不存在的 handle %u (code %u)", p->pid, m.handle, m.code);
                fail(th, SB_R_FAILED_REPLY);
                return;
            }
            node = r->node;
        } else {
            node = g_ctx_mgr[m.channel];  // ★ RetroBox: по каналу（channel 已校驗 <3）
        }
        if (!node || !node->owner) {
            fail(th, SB_R_DEAD_REPLY);
            return;
        }
        target = node->owner;
        if (!oneway) {
            if (th->stack && th->stack->to_thread != th) {
                logf("pid %d: 交易堆疊錯誤", p->pid);
                fail(th, SB_R_FAILED_REPLY);
                return;
            }
            // 目標行程若在呼叫鏈上有執行緒在等待，就交給它（遞迴呼叫）。
            for (Txn* t = th->stack.get(); t; t = t->from_parent.get())
                if (t->from && t->from->proc == target &&
                    t->from->channel == w->channel) target_thread = t->from;
        }
    }

    w->body.resize(sizeof m + dsize + osize + esize);
    memcpy(w->body.data() + sizeof m, body + sizeof m, dsize + osize + esize);
    uint8_t* data = w->body.data() + sizeof m;
    const uint64_t* offs = reinterpret_cast<const uint64_t*>(data + dsize);

    if (!target) {
        logf("pid %d: 交易目標行程不存在 code=%u", p->pid, m.code);
        fail(th, SB_R_DEAD_REPLY);
        return;
    }
    g_last_stage = "do_transaction:translate";
    std::vector<Undo> undo;
    uint64_t extra_checked = 0, fd_expect = 0;
    if (!translate(p, th, target, data, dsize, offs, osize / 8, w->fds.size(), &undo,
                   &extra_checked, &fd_expect)) {
        undo_translation(undo);
        if (reply) {
            send_failed_reply(in_reply_to, SB_R_FAILED_REPLY);
        }
        fail(th, SB_R_FAILED_REPLY);
        return;
    }

    // ★ RetroBox: 對帳——PTR payload 總長必須等於收到的 extra_size；fd 數
    // （FD 物件 + FDA num_fds 之和）必須等於 SCM_RIGHTS 實收。對不上視為壞交易，
    // 回 FAILED 讓寄件端明朗化，而非把半套資料送給 hwsm 再讓它 SIGSEGV。
    if (extra_checked != esize) {
        logf("pid %d: extra 對帳失敗 checked=%llu recv=%zu (code %u)", p->pid,
             (unsigned long long)extra_checked, esize, (unsigned)m.code);
        undo_translation(undo);
        if (reply) send_failed_reply(in_reply_to, SB_R_FAILED_REPLY);
        fail(th, SB_R_FAILED_REPLY);
        return;
    }
    if (fd_expect != w->fds.size()) {
        logf("pid %d: fd 對帳失敗 expect=%llu recv=%zu (code %u)", p->pid,
             (unsigned long long)fd_expect, w->fds.size(), (unsigned)m.code);
        undo_translation(undo);
        if (reply) send_failed_reply(in_reply_to, SB_R_FAILED_REPLY);
        fail(th, SB_R_FAILED_REPLY);
        return;
    }

    sb_txn out{};
    out.code = m.code;
    out.flags = m.flags;
    out.sender_pid = (reply || oneway) ? 0 : uint32_t(p->pid);
    out.sender_euid = p->uid;
    out.node_ptr = node ? node->ptr : 0;
    out.node_cookie = node ? node->cookie : 0;
    out.data_size = dsize;
    out.offsets_size = osize;
    out.extra_size = esize;
    memcpy(w->body.data(), &out, sizeof out);

    if (g_verbose) {
        std::string d = reply ? "" : describe(data, dsize, m.code);
        logf("%s %d:%u -> %d code=%u size=%zu obj=%zu fds=%zu%s %s",
             reply ? "REPLY" : "CALL ", p->pid, th->tid, target->pid, m.code, dsize,
             osize / 8, w->fds.size(), oneway ? " oneway" : "", d.c_str());
    }

    g_last_stage = "do_transaction:queue";
    if (reply) {
        if (!target_thread) {
            send_failed_reply(in_reply_to, SB_R_DEAD_REPLY);
            fail(th, SB_R_DEAD_REPLY);
            return;
        }
        target_thread->stack = in_reply_to->from_parent;
        in_reply_to->from = nullptr;
        ack(th);
        queue_thread(target_thread, std::move(w));
        return;
    }

    if (!node) {
        fail(th, SB_R_DEAD_REPLY);
        return;
    }
    node->txn_hold++;
    g_dirty.insert(node);
    node_acquire(node, nullptr);

    if (oneway) {
        w->oneway = node;
        ack(th);
        if (node->async_busy) {
            node->async_q.push_back(std::move(w));
        } else {
            node->async_busy = true;
            node->async_since = 0;
            queue_proc(target, std::move(w));
        }
        return;
    }

    TxnPtr t = std::make_shared<Txn>();
    t->from = th;
    t->from_parent = th->stack;
    t->node = node;
    th->stack = t;
    w->txn = t;
    ack(th);
    if (target_thread)
        queue_thread(target_thread, std::move(w));
    else
        queue_proc(target, std::move(w));
}

// ---------------------------------------------------------------- 參照與死亡通知

void do_ref(Thread* th, uint32_t op, uint32_t handle) {
    Proc* p = th->proc;
    Ref* r = lookup_ref(p, handle);
    if (!r && handle == 0 && (op == SB_REF_INCREFS || op == SB_REF_ACQUIRE)) {
        // ★ RetroBox: handle 0 = 任一未被自己持有的 channel context manager（Treble 三通道）
        for (int c = 0; c < 3; c++)
            if (g_ctx_mgr[c] && g_ctx_mgr[c]->owner != p) { r = ref_for_node(p, g_ctx_mgr[c]); break; }
    }
    if (!r) {
        VLOG("pid %d: ref op %u 對不存在的 handle %u", p->pid, op, handle);
        return;
    }
    Node* n = r->node;
    switch (op) {
    case SB_REF_INCREFS: ref_inc(r, false); node_acquire(n, nullptr); break;
    case SB_REF_ACQUIRE: ref_inc(r, true); node_acquire(n, nullptr); break;
    case SB_REF_RELEASE:
    case SB_REF_RELEASE_BUF: ref_dec(r, true); break;
    case SB_REF_DECREFS:
    case SB_REF_DECREFS_BUF: ref_dec(r, false); break;
    default: logf("pid %d: 未知的 ref op %u", p->pid, op);
    }
}

void do_death(Thread* th, const sb_death& d) {
    Proc* p = th->proc;
    Ref* r = lookup_ref(p, d.handle);
    if (!r) {
        logf("pid %d: death 通知對不存在的 handle %u", p->pid, d.handle);
        return;
    }
    if (d.op == 0) {
        if (r->death) return;
        r->death = true;
        r->death_cookie = d.cookie;
        if (!r->node->owner) {
            auto w = make_u64_work(SB_R_DEAD_BINDER, d.cookie);
            if (th->looper) queue_thread(th, std::move(w));
            else queue_proc(p, std::move(w));
        }
        return;
    }
    if (!r->death || r->death_cookie != d.cookie) return;
    r->death = false;
    auto done = make_u64_work(SB_R_CLEAR_DEATH_DONE, d.cookie);
    // 若 DEAD_BINDER 還沒送出，CLEAR 完成必須排在它後面。
    for (auto* q : {&p->todo, &th->todo}) {
        for (auto it = q->begin(); it != q->end(); ++it) {
            if ((*it)->type == SB_R_DEAD_BINDER && (*it)->cookie == d.cookie) {
                q->insert(it + 1, std::move(done));
                return;
            }
        }
    }
    if (th->looper) queue_thread(th, std::move(done));
    else queue_proc(p, std::move(done));
}

// ---------------------------------------------------------------- 生命週期

void release_thread(Thread* th) {
    Proc* p = th->proc;
    p->threads.erase(th);
    th->credits = 0;
    TxnPtr t = th->stack;
    TxnPtr owed = (t && t->to_thread == th) ? t : nullptr;
    while (t) {
        if (t->to_thread == th) {
            t->to_thread = nullptr;
            t = t->to_parent;
        } else if (t->from == th) {
            t->from = nullptr;
            t = t->from_parent;
        } else {
            break;
        }
    }
    th->stack = nullptr;
    if (owed) send_failed_reply(owed, SB_R_DEAD_REPLY);
    std::deque<WorkPtr> todo;
    todo.swap(th->todo);
    for (auto& w : todo) {
        if (w->txn) send_failed_reply(w->txn, SB_R_DEAD_REPLY);
        else if (w->oneway) release_async(w->oneway);
    }
    if (th->async_node) {
        Node* n = th->async_node;
        th->async_node = nullptr;
        release_async(n);
    }
    // ★ RetroBox: 註冊 context manager 的執行緒死了就把名額放掉,即使該
    // Proc 還活著(QEMU 模式全 guest 共用一個 Proc、原生模式 pid 分裂時
    // 同理)。否則下一個 servicemanager 永遠 EBUSY,四次後 init panic
    // (diag 20261228-0753)。
    for (int c = 0; c < 3; c++) {
        if (g_ctx_mgr_thr[c] == th) {
            g_ctx_mgr_thr[c] = nullptr;
            if (g_ctx_mgr[c] && g_ctx_mgr[c]->owner == th->proc) {
                g_ctx_mgr[c] = nullptr;
                logf("context manager ch%d 已釋放 (註冊執行緒結束)", c);
            }
        }
    }
    delete th;
}

void destroy_proc(Proc* p) {
    VLOG("行程 %d 結束", p->pid);
    g_procs.erase(p->pid);
    // 1. 自己的節點先脫離擁有者（之後的 release_async 只做記帳），並通知訂閱者。
    for (auto& kv : p->nodes) {
        Node* n = kv.second;
        n->owner = nullptr;
        for (int c = 0; c < 3; c++)   // ★ RetroBox
            if (n == g_ctx_mgr[c]) g_ctx_mgr[c] = nullptr;
        n->txn_hold -= int(n->async_q.size());
        n->async_q.clear();
        for (Ref* r : n->refs) {
            if (r->death && r->proc != p)
                queue_proc(r->proc, make_u64_work(SB_R_DEAD_BINDER, r->death_cookie));
        }
        g_dirty.insert(n);
    }
    p->nodes.clear();
    // 2. 放掉執行緒；等待它們回覆的呼叫端會收到 DEAD_REPLY。
    std::vector<Thread*> threads(p->threads.begin(), p->threads.end());
    for (Thread* th : threads) {
        if (th->conn) {
            th->conn->thread = nullptr;
            close_conn(th->conn);
        }
        release_thread(th);
    }
    if (p->pump) {
        Conn* c = p->pump;
        p->pump = nullptr;
        c->proc = nullptr;
        close_conn(c);
    }
    // 3. 尚未投遞的工作。
    std::deque<WorkPtr> todo;
    todo.swap(p->todo);
    for (auto& w : todo) {
        if (w->txn) send_failed_reply(w->txn, SB_R_DEAD_REPLY);
        else if (w->oneway) release_async(w->oneway);
    }
    // 4. 釋放持有的參照。
    while (!p->refs.empty()) delete_ref(p->refs.begin()->second);
    delete p;
}

void close_conn(Conn* c) {
    if (c->closed) return;
    c->closed = true;
    epoll_ctl(g_epoll, EPOLL_CTL_DEL, c->fd, nullptr);
    g_conns.erase(c->fd);
    close(c->fd);
    c->fd = -1;
    g_graveyard.push_back(c);
    Proc* p = c->proc;
    c->proc = nullptr;
    if (c->thread) {
        Thread* th = c->thread;
        c->thread = nullptr;
        th->conn = nullptr;
        release_thread(th);
    }
    if (c->is_pump && p && p->pump == c) p->pump = nullptr;
    if (p && p->threads.empty() && !p->pump && g_procs.count(p->pid) && g_procs[p->pid] == p)
        destroy_proc(p);
}

void hello(Conn* c, const sb_hdr& h, const sb_hello& b) {
    int pid = int(b.pid);
    if (c->peer_pid > 0 && c->peer_pid != pid) {
        // ★ RetroBox: client pid 快取過期時以核心 cred 為準
        logf("hello: pid 修正 %d -> %d (SO_PEERCRED)", pid, c->peer_pid);
        pid = c->peer_pid;
    }
    // execve 之後同一個 pid 會重新連線：先把舊連線讀完（含 EOF），
    // 避免新舊映像的節點混在同一個 Proc。
    auto it = g_procs.find(pid);
    if (it != g_procs.end()) {
        Proc* old = it->second;
        std::vector<Conn*> others;
        for (Thread* t : old->threads)
            if (t->conn && t->conn != c) others.push_back(t->conn);
        if (old->pump && old->pump != c) others.push_back(old->pump);
        for (Conn* o : others)
            if (!o->closed) on_readable(o);
    }
    Proc*& p = g_procs[pid];
    if (!p) {
        p = new Proc;
        p->pid = pid;
        VLOG("行程 %d 加入 (uid %u)", pid, b.uid);
    }
    p->uid = b.uid;
    p->gid = b.gid;
    c->proc = p;
    if (b.first == 2) {
        c->is_pump = true;
        p->pump = c;
        p->pump_signaled = false;
        wake_proc(p);
        return;
    }
    Thread* th = new Thread;
    th->proc = p;
    th->conn = c;
    th->tid = h.tid;
    th->channel = b.channel < 3 ? b.channel : 0;  // ★ RetroBox: channel 分流投遞
    c->thread = th;
    p->threads.insert(th);
    send_thread(th, SB_R_OK, nullptr, 0);   // seq = 1
}

void handle_message(Conn* c, const sb_hdr& h, const uint8_t* body, size_t blen,
                    std::vector<int>& fds) {
    auto drop_fds = [&] {
        for (int f : fds) close(f);
        fds.clear();
    };
    if (h.type == SB_HELLO) {
        drop_fds();
        if (blen >= sizeof(sb_hello) && !c->proc) {
            sb_hello b;
            memcpy(&b, body, sizeof b);
            hello(c, h, b);
        }
        return;
    }
    g_last_stage = "handle_message";
    Thread* th = c->thread;
    if (!th) {
        drop_fds();
        return;
    }
    Proc* p = th->proc;
    switch (h.type) {
    case SB_SET_CTX_MGR: {
        // ★ RetroBox: body 前 4 bytes = channel（舊 shim 不帶 body 時預設 0）
        uint32_t ch = 0;
        if (blen >= 4) memcpy(&ch, body, 4);
        if (ch >= 3) ch = 0;
        if (g_ctx_mgr[ch] && g_ctx_mgr[ch]->owner) {
            int32_t err = -EBUSY;
            send_thread(th, SB_R_ERROR, &err, sizeof err);
            break;
        }
        Node* n = new_node(p, 0, 0);
        n->has_strong = n->has_weak = true;
        n->home_strong = 1;
        g_ctx_mgr[ch] = n;
        g_ctx_mgr_thr[ch] = th;
        logf("context manager ch%u = pid %d", ch, p->pid);
        send_thread(th, SB_R_OK, nullptr, 0);
        break;
    }
    case SB_SET_MAX_THREADS:
        if (blen >= 4) memcpy(&p->max_threads, body, 4);
        break;
    case SB_TRANSACT:
    case SB_REPLY:
        do_transaction(th, h.type == SB_REPLY, body, blen, fds);
        break;
    case SB_REF:
        if (blen >= sizeof(sb_ref)) {
            sb_ref r;
            memset(&r, 0, sizeof r);
            memcpy(&r, body, std::min<size_t>(blen, sizeof r));
            do_ref(th, r.op, r.handle);  // ★ RetroBox: channel 由 handle 0 的查詢處理（見 do_ref）
        }
        break;
    case SB_REF_DONE:
    case SB_NODE_FREE:
        if (blen >= sizeof(sb_ptr_cookie)) {
            sb_ptr_cookie pc;
            memcpy(&pc, body, sizeof pc);
            auto it = p->nodes.find(pc.ptr);
            if (it == p->nodes.end()) break;
            Node* n = it->second;
            if (h.type == SB_REF_DONE) {
                if (pc.op == SB_REF_INCREFS) n->pending_weak = false;
                else n->pending_strong = false;
            } else {
                int& c2 = pc.op == 1 ? n->home_strong : n->home_weak;
                if (c2 > 0) c2--;
            }
            g_dirty.insert(n);
        }
        break;
    case SB_LOOPER:
        if (blen >= 4) {
            uint32_t op;
            memcpy(&op, body, 4);
            if (op == 0) {
                if (p->requested) p->requested--;
                p->started++;
                th->looper = true;
            } else {
                th->looper = op == 1;
            }
        }
        break;
    case SB_DEATH:
        if (blen >= sizeof(sb_death)) {
            sb_death d;
            memcpy(&d, body, sizeof d);
            do_death(th, d);
        }
        break;
    case SB_DEAD_DONE:
        break;
    case SB_WAIT:
        th->credits = 1;
        p->pump_signaled = false;
        deliver(th);
        wake_proc(p);
        break;
    case SB_UNWAIT:
        th->credits = 0;
        wake_proc(p);
        break;
    case SB_ASYNC_DONE:
        if (th->async_node) {
            Node* n = th->async_node;
            th->async_node = nullptr;
            release_async(n);
        }
        break;
    case SB_BYE:
        break;   // 緊接著的 EOF 會清理
    default:
        logf("pid %d: 未知訊息 %u", p->pid, h.type);
    }
    drop_fds();
}

void on_readable(Conn* c) {
    for (;;) {
        uint8_t buf[65536];
        iovec iov{buf, sizeof buf};
        char cbuf[CMSG_SPACE(sizeof(int) * SB_MAXFDS)];
        msghdr m{};
        m.msg_iov = &iov;
        m.msg_iovlen = 1;
        m.msg_control = cbuf;
        m.msg_controllen = sizeof cbuf;
        ssize_t n = recvmsg(c->fd, &m, MSG_DONTWAIT | MSG_CMSG_CLOEXEC);
        if (n < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) break;
            close_conn(c);
            return;
        }
        for (cmsghdr* cm = CMSG_FIRSTHDR(&m); cm; cm = CMSG_NXTHDR(&m, cm)) {
            if (cm->cmsg_level != SOL_SOCKET || cm->cmsg_type != SCM_RIGHTS) continue;
            size_t cnt = (cm->cmsg_len - CMSG_LEN(0)) / sizeof(int);
            for (size_t i = 0; i < cnt; i++) {
                int f;
                memcpy(&f, CMSG_DATA(cm) + i * sizeof(int), sizeof f);
                c->in_fds.push_back(f);
            }
        }
        if (n == 0) {
            close_conn(c);
            return;
        }
        c->in.insert(c->in.end(), buf, buf + n);

        size_t pos = 0;
        while (!c->closed && c->in.size() - pos >= sizeof(sb_hdr)) {
            sb_hdr h;
            memcpy(&h, c->in.data() + pos, sizeof h);
            if ((h.flags & SB_F_MAGIC_MASK) != SB_F_MAGIC || h.len < sizeof h ||
                h.len > kMaxMsg) {
                logf("fd %d: 訊息流錯亂 (len=%u type=%u)，中斷連線", c->fd, h.len, h.type);
                close_conn(c);
                return;
            }
            if (c->in.size() - pos < h.len) break;
            std::vector<int> fds;
            for (uint16_t i = 0; i < h.nfds && !c->in_fds.empty(); i++) {
                fds.push_back(c->in_fds.front());
                c->in_fds.pop_front();
            }
            std::vector<uint8_t> body(c->in.begin() + pos + sizeof h, c->in.begin() + pos + h.len);
            pos += h.len;
            handle_message(c, h, body.data(), body.size(), fds);
        }
        if (c->closed) return;
        c->in.erase(c->in.begin(), c->in.begin() + pos);
        if (size_t(n) < sizeof buf) break;
    }
}

void accept_conn() {
    for (;;) {
        int fd = accept4(g_listen, nullptr, nullptr, SOCK_CLOEXEC | SOCK_NONBLOCK);
        if (fd < 0) return;
        Conn* c = new Conn;
        c->fd = fd;
        {   // ★ RetroBox: 身分以核心 cred 為準,不信 HELLO 的 pid
            // (bionic getpid() 是 TLS 快取,raw-clone fork 後全是主行程
            // 的 pid,diag 20261228-0753 三個 manager 全登記 28251)。
            struct ucred cr{};
            socklen_t cl = sizeof cr;
            if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cr, &cl) == 0 && cr.pid > 0)
                c->peer_pid = (int)cr.pid;
        }
        g_conns[fd] = c;
        epoll_event ev{};
        ev.events = EPOLLIN;
        ev.data.fd = fd;
        epoll_ctl(g_epoll, EPOLL_CTL_ADD, fd, &ev);
    }
}

bool process_gone(int pid) {
    char path[64], buf[256];
    snprintf(path, sizeof path, "/proc/%d/stat", pid);
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return errno == ENOENT;
    ssize_t n = read(fd, buf, sizeof buf - 1);
    close(fd);
    if (n <= 0) return true;
    buf[n] = 0;
    const char* paren = strrchr(buf, ')');
    return paren && paren[1] == ' ' && (paren[2] == 'Z' || paren[2] == 'X');
}

void periodic() {
    std::vector<Proc*> gone;
    for (auto& kv : g_procs)
        if (process_gone(kv.first)) gone.push_back(kv.second);
    for (Proc* p : gone)
        if (g_procs.count(p->pid) && g_procs[p->pid] == p) destroy_proc(p);
    int64_t now = now_ms();
    std::vector<Node*> stuck;
    for (Node* n : g_nodes)
        if (n->async_busy && n->async_since && now - n->async_since > kAsyncTimeoutMs)
            stuck.push_back(n);
    for (Node* n : stuck) {
        for (auto& kv : g_procs)
            for (Thread* t : kv.second->threads)
                if (t->async_node == n) t->async_node = nullptr;
        VLOG("節點 %llu 的 oneway 超時，放行下一個", (unsigned long long)n->id);
        release_async(n);
    }
}

void dump_state() {
    logf("=== 狀態：%zu 行程、%zu 節點 ===", g_procs.size(), g_nodes.size());
    for (auto& kv : g_procs) {
        Proc* p = kv.second;
        logf("pid %d uid %u: threads=%zu todo=%zu nodes=%zu refs=%zu max=%u started=%u%s",
             p->pid, p->uid, p->threads.size(), p->todo.size(), p->nodes.size(),
             p->refs.size(), p->max_threads, p->started,
             (g_ctx_mgr[0] && g_ctx_mgr[0]->owner == p) || (g_ctx_mgr[1] && g_ctx_mgr[1]->owner == p) || (g_ctx_mgr[2] && g_ctx_mgr[2]->owner == p) ? " [ctxmgr]" : "");  // ★ RetroBox
        for (Thread* t : p->threads) {
            std::string st;
            for (Txn* x = t->stack.get(); x;) {
                if (x->to_thread == t) {
                    st += " in<-" + std::to_string(x->from ? x->from->proc->pid : 0);
                    x = x->to_parent.get();
                } else {
                    st += " out->" + std::to_string(x->to_thread ? x->to_thread->proc->pid : 0);
                    x = x->from_parent.get();
                }
            }
            if (!st.empty() || !t->todo.empty())
                logf("   tid %u looper=%d credits=%d todo=%zu%s", t->tid, t->looper,
                     t->credits, t->todo.size(), st.c_str());
        }
    }
}

}  // namespace

int main(int argc, char** argv) {
    const char* path = nullptr;
    std::vector<const char*> fifos;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-v")) g_verbose = 1;
        else if (!strcmp(argv[i], "--binder64")) g_binder64 = true;
        else if (!strcmp(argv[i], "--fifo") && i + 1 < argc) fifos.push_back(argv[++i]);
        else path = argv[i];
    }
    if (!path) {
        fprintf(stderr, "用法: binderd [-v] [--binder64] [--fifo <路徑>]... <socket 路徑>\n");
        return 2;
    }
    // 宿主端需要的具名管道（例如模擬 /sys/power/wait_for_fb_*）。在監聽之前
    // 建好：宿主看到 socket 出現就代表管道也就緒了。Java 沒有 mkfifo。
    for (const char* f : fifos) {
        // 父目錄不保證存在：1.1 的 sys/android_power/ 是 Build #48
        // 新加的舊路徑，樹裡沒有這個目錄，mkfifo 直接 ENOENT，
        // binderd 開機就退（1.1 回歸）。逐段 mkdir -p 父目錄，
        // 已存在（EEXIST）不算錯。
        std::string parent(f);
        size_t slash = parent.rfind('/');
        if (slash != std::string::npos && slash > 0) {
            parent.resize(slash);
            for (size_t i = 1; i <= parent.size(); i++) {
                if (i == parent.size() || parent[i] == '/') {
                    std::string dir = parent.substr(0, i);
                    if (mkdir(dir.c_str(), 0777) < 0 && errno != EEXIST) {
                        fprintf(stderr, "mkdir %s: %s\n", dir.c_str(), strerror(errno));
                        return 1;
                    }
                }
            }
        }
        unlink(f);
        if (mkfifo(f, 0666) < 0 || chmod(f, 0666) < 0) {
            fprintf(stderr, "mkfifo %s: %s\n", f, strerror(errno));
            return 1;
        }
    }
    signal(SIGPIPE, SIG_IGN);
    {
        struct sigaction sa{};
        sa.sa_sigaction = fatal_signal;
        sa.sa_flags = SA_SIGINFO;
        sigemptyset(&sa.sa_mask);
        sigaction(SIGSEGV, &sa, nullptr);
        sigaction(SIGABRT, &sa, nullptr);
        sigaction(SIGBUS, &sa, nullptr);
        sigaction(SIGSYS, &sa, nullptr);
    }
    signal(SIGUSR1, [](int) { g_dump = 1; });
    setvbuf(stderr, nullptr, _IOLBF, 0);

    sockaddr_un a{};
    a.sun_family = AF_UNIX;
    if (strlen(path) >= sizeof a.sun_path) {
        logf("socket 路徑太長: %s", path);
        return 1;
    }
    strcpy(a.sun_path, path);
    unlink(path);
    g_listen = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (g_listen < 0 || bind(g_listen, reinterpret_cast<sockaddr*>(&a), sizeof a) < 0 ||
        listen(g_listen, 128) < 0) {
        logf("無法監聽 %s: %s", path, strerror(errno));
        return 1;
    }
    chmod(path, 0600);
    g_epoll = epoll_create1(EPOLL_CLOEXEC);
    epoll_event ev{};
    ev.events = EPOLLIN;
    ev.data.fd = g_listen;
    epoll_ctl(g_epoll, EPOLL_CTL_ADD, g_listen, &ev);
    logf("監聽 %s", path);

    int64_t last_tick = now_ms();
    for (;;) {
        epoll_event events[64];
        int n = epoll_wait(g_epoll, events, 64, 500);
        if (n < 0 && errno != EINTR) {
            logf("epoll: %s", strerror(errno));
            return 1;
        }
        for (int i = 0; i < n; i++) {
            int fd = events[i].data.fd;
            if (fd == g_listen) {
                accept_conn();
                continue;
            }
            auto it = g_conns.find(fd);
            if (it == g_conns.end()) continue;
            Conn* c = it->second;
            if (events[i].events & EPOLLOUT) flush(c);
            if (!c->closed && (events[i].events & (EPOLLIN | EPOLLHUP | EPOLLERR)))
                on_readable(c);
        }
        while (!g_dirty.empty()) {
            Node* node = *g_dirty.begin();
            g_dirty.erase(g_dirty.begin());
            node_update(node);
        }
        for (Conn* c : g_graveyard) delete c;
        g_graveyard.clear();
        if (now_ms() - last_tick >= 500) {
            last_tick = now_ms();
            periodic();
        }
        if (g_dump) {
            g_dump = 0;
            dump_state();
        }
    }
}
