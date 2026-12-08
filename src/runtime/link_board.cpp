// The link board, simulated (link_board.h)
#include "link_board.h"

#include <chrono>
#include <cstdio>
#include <cstring>
#include <thread>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#endif

static_assert(std::atomic<uint32_t>::is_always_lock_free && std::atomic<uint64_t>::is_always_lock_free,
              "the shared slots are plain words");

namespace {

// Registers, by their number on the board (the game's address & 0x1FF, halved)
constexpr uint32_t REG_IRQ_ACK = 0x00, REG_STATUS0 = 0x88, REG_STATUS1 = 0x8A, REG_RUN = 0xC0;
// The board's settings, left by the game in its program RAM (0xC0020800...)
constexpr uint32_t PROG_PLACE = 0x400, PROG_SIZE = 0x402, PROG_BLOCK = 0x404;
constexpr uint32_t TX = 0x100;   // the game's own block in the shared RAM; the others' follow it

void put16be(uint8_t* p, uint16_t v) { p[0] = uint8_t(v >> 8), p[1] = uint8_t(v); }
void put16le(uint8_t* p, uint16_t v) { p[0] = uint8_t(v), p[1] = uint8_t(v >> 8); }

const char* state_name(LinkBoard::State s) {
    static const char* const names[] = {"start", "init", "waiting for the other cabinets", "running", "broken"};
    return names[int(s)];
}

}   // namespace

bool LinkBoard::open(const std::string& name, int node, int nodes) {
#ifdef _WIN32
    HANDLE map = CreateFileMappingA(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, DWORD(sizeof(LinkShared)),
                                    ("Local\\" + name).c_str());
    if (!map) {
        fprintf(stderr, "[link] the shared memory '%s' could not be made (error %lu)\n", name.c_str(), GetLastError());
        return false;
    }
    void* view = MapViewOfFile(map, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(LinkShared));
    if (!view) {
        fprintf(stderr, "[link] the shared memory '%s' could not be mapped (error %lu)\n", name.c_str(), GetLastError());
        CloseHandle(map);
        return false;
    }
    attach(static_cast<LinkShared*>(view), node, nodes);   // (kept until the process ends)
    shared_->node[node].pid = GetCurrentProcessId();
    shared_->node[node].window = 0;
    pauses_seen_ = shared_->pause_requests;
    entries_seen_ = shared_->entry_requests;
    settings_seen_ = shared_->settings_changes;
    // An event a cabinet: a board waiting for the others' block sleeps on its
    // own, and the others set it when they leave theirs (a timed sleep is as
    // coarse as the system's clock: 15.6 ms unless something asked for more,
    // which held two copies without a window at 64 frames a second)
    for (int j = 0; j < nodes; j++)
        wake_[j] = CreateEventA(nullptr, FALSE, FALSE, ("Local\\" + name + ".wake" + std::to_string(j)).c_str());
    printf("[link] cabinet %d of %d on '%s'\n", node + 1, nodes, name.c_str());
    return true;
#else
    (void)name, (void)node, (void)nodes;
    return false;
#endif
}

void LinkBoard::attach(LinkShared* shared, int node, int nodes) {
    shared_ = shared;
    node_ = node;
    nodes_ = nodes;
    // A slot left over by a copy of the program that ended without leaving
    LinkShared::Node& me = shared_->node[node_];
    me.joined = 0;
    me.session++;
    me.seq = 0;
    joined_ = false;
    running_ = false;
    state_ = State::Start;
}

bool LinkBoard::cabinet_process(uint32_t pid) const {
    if (!shared_ || !pid) return false;
    for (int j = 0; j < nodes_; j++)
        if (shared_->node[j].pid == pid) return true;
    return false;
}

bool LinkBoard::take_pause_request() {
    if (!shared_) return false;
    const uint32_t now = shared_->pause_requests;
    if (now == pauses_seen_) return false;
    pauses_seen_ = now;
    return true;
}

bool LinkBoard::take_settings_change() {
    if (!shared_) return false;
    const uint32_t now = shared_->settings_changes;
    if (now == settings_seen_) return false;
    settings_seen_ = now;
    return true;
}

bool LinkBoard::take_entry_request() {
    if (!shared_) return false;
    const uint32_t now = shared_->entry_requests;
    if (now == entries_seen_) return false;
    entries_seen_ = now;
    return true;
}

void LinkBoard::notify() {
#ifdef _WIN32
    for (int j = 0; j < nodes_; j++)
        if (j != node_ && wake_[j]) SetEvent(static_cast<HANDLE>(wake_[j]));
#endif
}

void LinkBoard::wait_brief() {
#ifdef _WIN32
    if (wake_[node_]) {
        WaitForSingleObject(static_cast<HANDLE>(wake_[node_]), 20);
        return;
    }
#endif
    std::this_thread::sleep_for(std::chrono::microseconds(200));
}

// A copy of the program that ends without leaving the link (its frames run
// out, it is closed or it fails) would keep the others waiting for the whole
// timeout: its process is watched instead
bool LinkBoard::peer_gone(int j) {
#ifdef _WIN32
    if (!wake_[node_]) return false;   // (not opened by name: a test's boards, threads of one process)
    const uint32_t pid = shared_->node[j].pid;
    if (!pid) return false;
    if (peer_pid_[j] != pid && peer_process_[j]) {   // (another copy has that place now)
        CloseHandle(HANDLE(peer_process_[j]));
        peer_process_[j] = nullptr;
    }
    peer_pid_[j] = pid;
    if (!peer_process_[j]) {
        peer_process_[j] = OpenProcess(SYNCHRONIZE, FALSE, pid);
        if (!peer_process_[j]) return GetLastError() == ERROR_INVALID_PARAMETER;   // no such process any more
    }
    return WaitForSingleObject(HANDLE(peer_process_[j]), 0) == WAIT_OBJECT_0;
#else
    (void)j;
    return false;
#endif
}

uint8_t LinkBoard::read8(uint32_t a) const {
    const uint32_t k = a & 3;
    switch ((a >> 16) & 3) {
    case 0: return comm_[ext_][a & 0xFFFF];
    case 1: {
        if ((a & 0xFFFF) >= 0x200 || k >= 2 || !running_) return 0;
        uint16_t v = 0;
        switch ((a & 0x1FC) >> 1) {
        case REG_IRQ_ACK: v = irq_ack_; break;
        case REG_STATUS0: v = status0_; break;
        case REG_STATUS1: v = status1_; break;
        }
        return uint8_t(k ? v >> 8 : v);
    }
    default: return k < 2 ? prog_[((a & 0x1FFFC) >> 1) + k] : 0;
    }
}

void LinkBoard::write8(uint32_t a, uint8_t v) {
    const uint32_t k = a & 3;
    switch ((a >> 16) & 3) {
    case 0: comm_[ext_][a & 0xFFFF] = v; break;
    case 1:
        if ((a & 0xFFFF) >= 0x200) break;
        if (k == 0) latch_ = v;
        if (k == 1) write_reg((a & 0x1FC) >> 1, uint16_t(latch_ | v << 8));
        break;
    default:
        if (k < 2) prog_[((a & 0x1FFFC) >> 1) + k] = v;
        break;
    }
}

void LinkBoard::write_reg(uint32_t reg, uint16_t v) {
    switch (reg) {
    case REG_IRQ_ACK: irq_ack_ = v; break;
    case REG_STATUS0: status0_ = v; break;
    case REG_STATUS1: status1_ = v; break;
    case REG_RUN:
        if (!v) reset();
        if (bool(v) != running_) printf("[link] the board %s\n", v ? "starts" : "stops");
        running_ = v != 0;
        break;
    }
}

void LinkBoard::reset() {
    leave();
    running_ = false;
    state_ = State::Start;
}

void LinkBoard::join() {
    LinkShared::Node& me = shared_->node[node_];
    me.seq = 0;
    me.session++;
    me.joined = 1;
    joined_ = true;
}

LinkBoard::Call LinkBoard::claim_call(uint16_t key, uint64_t now_ms) {
    if (!shared_) return Call::Say;
    auto recent = [&](uint64_t c, uint64_t within) {   // (a time a moment after now: the other copy read the clock later)
        const uint64_t t = c >> 24;
        return c != 0 && (t >= now_ms || now_ms - t < within);
    };
    auto other_said = [&](uint64_t c) { return int((c >> 16) & 0xFF) != node_ && uint16_t(c) == key && recent(c, SAME_CALL_MS); };
    const uint64_t mine = (now_ms & 0xFFFFFFFFFFull) << 24 | uint64_t(node_) << 16 | key;
    // call_last orders two copies saying the same call at the same moment: the second
    // one's exchange fails, it looks again and sees the first one's
    uint64_t last = shared_->call_last.load();
    for (;;) {
        if (other_said(last)) return Call::Skip;
        for (int j = 0; j < nodes_; j++)
            if (j != node_ && other_said(shared_->node[j].call.load())) return Call::Skip;
        if (shared_->call_last.compare_exchange_weak(last, mine)) break;
    }
    shared_->node[node_].call = mine;
    for (int j = 0; j < nodes_; j++) {
        const uint64_t c = shared_->node[j].call.load();
        if (j != node_ && uint16_t(c) != key && recent(c, TALKING_MS)) return Call::Quiet;
    }
    return Call::Say;
}

void LinkBoard::leave() {
    if (!joined_) return;
    shared_->node[node_].joined = 0;   // (its last block stays for whoever is still reading it)
    joined_ = false;
    notify();
}

void LinkBoard::close() {
    if (shared_) leave();
}

bool LinkBoard::peers_joined() const {
    for (int j = 0; j < nodes_; j++)
        if (j != node_ && !shared_->node[j].joined) return false;
    return true;
}

void LinkBoard::frame() {
    if (!shared_ || !running_) return;
    const State was = state_;
    switch (state_) {
    case State::Start:
        memset(comm_, 0, sizeof comm_);
        status0_ = 0;
        status1_ = 0xE000;   // not ready: the game's check waits for 0
        state_ = State::Init;
        break;
    case State::Init:
        // The game's commands (0x8000, 0x9000, 0xB001, 0xA000, 0xB000, 0xA000,
        // 0xF000: 0x79318, 0x7944C), one at a time: it waits for bit 15 to go,
        // and after 0x9000 for the low 12 bits to be 0 (the board's own test)
        if (status0_ & 0x8000) {
            irq_ack_ |= 1;
            if (status0_ == 0xF000) {   // the last one: set up
                status1_ = 0;
                put16be(board() + 0x70, 1);
                state_ = State::Testing;
                join();
            }
            status0_ = 0;
        }
        break;
    case State::Testing:   // CHECKING NETWORK: until every cabinet is there
        status0_++;
        if (peers_joined()) go_ready();
        break;
    case State::Ready:
        counter_++;
        put16be(board() + 4, counter_);
        if (exchange()) {
            ext_ ^= 1;   // what came in is the game's to read; its block of this frame goes out with the next
        } else {
            status1_ = 0x0040;   // not 0x2000 any more: the game restarts and checks the network again
            state_ = State::Error;
            broken_ = true;
            leave();
        }
        break;
    case State::Error: break;
    }
    if (state_ != was) {
        printf("[link] %s", state_name(state_));
        if (state_ == State::Ready) printf(": %d cabinets, this one %d, %u bytes a frame", nodes_, node_ + 1, block_);
        if (state_ == State::Error) printf(" after %u frames", seq_);
        printf("\n");
        fflush(stdout);
    }
}

void LinkBoard::go_ready() {
    block_ = prog16(PROG_BLOCK);
    if (!block_ || block_ > LinkShared::MAX_BLOCK || TX + (uint32_t(nodes_) + 1) * block_ > 0x10000) {
        printf("[link] the game asked for blocks of %u bytes: not a size this board knows\n", block_);
        status1_ = 0x0040;
        state_ = State::Error;
        leave();
        return;
    }
    for (int j = 0; j < nodes_; j++) peer_session_[j] = shared_->node[j].session;
    seq_ = 0;
    counter_ = 0;
    // What the board tells the game: the link runs (0x2000), how many
    // cabinets (bits 5-9) and which one this is (bits 0-4, from 1): 0x79560
    status0_ = 0;
    status1_ = uint16_t(0x2021 + (nodes_ - 1) * 0x20 + node_);
    // The head of the shared RAM (the board's own notes; the game is not seen reading them)
    const uint16_t size = prog16(PROG_SIZE);
    for (auto& half : comm_) {
        put16le(half + 2, prog16(PROG_PLACE));
        put16le(half + 0, uint16_t(nodes_ - 1));
        put16le(half + 6, uint16_t(node_));
        put16be(half + 4, 0);
        put16be(half + 0xA, uint16_t(TX + block_));
        put16be(half + 0x8, uint16_t(size - block_ - 1));
        put16be(half + 0xE, uint16_t(TX));
        put16be(half + 0xC, uint16_t(size - block_ + 0x200));
    }
    state_ = State::Ready;
}

// This frame's block out, the others' of the same frame in. false: a cabinet
// left or took too long
bool LinkBoard::exchange() {
    using clock = std::chrono::steady_clock;
    uint8_t* ram = board();
    const int slot = int(seq_ & 1);
    LinkShared::Node& me = shared_->node[node_];
    memcpy(me.block[slot], ram + TX, block_);
    me.seq = seq_ + 1;
    notify();

    auto give_up = clock::now() + std::chrono::milliseconds(timeout_ms_);
    for (int j = 0; j < nodes_; j++) {
        if (j == node_) continue;
        const LinkShared::Node& peer = shared_->node[j];
        for (int spins = 0;; spins++) {
            const bool same = peer.session == peer_session_[j];
            if (same && peer.seq >= seq_ + 1) break;
            if (!same || !peer.joined) {
                printf("[link] cabinet %d left the link\n", j + 1);
                return false;
            }
            if (spins < 200) {
                std::this_thread::yield();
            } else {
                if (shared_->paused) give_up = clock::now() + std::chrono::milliseconds(timeout_ms_);   // (nobody is late in a pause)
                if (clock::now() > give_up) {
                    printf("[link] no answer from cabinet %d in %d ms\n", j + 1, timeout_ms_);
                    return false;
                }
                wait_brief();
                if (peer_gone(j) && !(peer.session == peer_session_[j] && peer.seq >= seq_ + 1)) {
                    printf("[link] cabinet %d's copy of the game has ended\n", j + 1);
                    return false;
                }
            }
        }
    }
    // Round the ring: the cabinet before this one first, this one's own block last
    for (int k = 1; k <= nodes_; k++) {
        const int from = ((node_ - k) % nodes_ + nodes_) % nodes_;
        const uint8_t* src = from == node_ ? me.block[slot] : shared_->node[from].block[slot];
        memcpy(ram + TX + uint32_t(k) * block_, src, block_);
    }
    seq_++;
    return true;
}
