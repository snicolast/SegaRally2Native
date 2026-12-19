// The communication (link) board Sega Rally 2 races other cabinets through,
// simulated: not its 68000 program, only what the game sees of it.
//
// The game sees three things at 0xC0000000 (16-bit devices on a 32-bit bus:
// of each 32-bit word only bytes 0 and 1 are the board's, low byte first):
//
//   0xC0000000  64 KB of RAM shared with the board. The game writes its own
//               block at 0x100 every frame and reads the other cabinets' from
//               0x900 on, a block (0x800 bytes) each: the cabinet before it in
//               the ring first, then the one before that..., its own block
//               last, back from its way round the ring
//   0xC0010000  registers: 0x110 commands and their answer, 0x114 the link's
//               state (0x2000 running, with the count of cabinets and this
//               one's place), 0x180 the board's run switch
//   0xC0020000  the board's program RAM: the game tests it, uploads the 68000
//               program and leaves its settings at 0x800 (this cabinet's
//               place, the RAM's size, the block's size)
//
// The game does the rest itself: the cabinets agree on a magic word, send
// each other their settings (LINK TYPE must be 1, 2, 3... with no gaps) and
// from then on a block of game state a frame (0x38AE8, 0x79938, 0x7A3D8).
//
// Here every cabinet is a copy of the program (a process), and the ring is a
// piece of memory they all see (LinkShared). Each frame a board leaves its
// block there and waits for the others' block of the same frame, so the
// copies run frame by frame together, as the cabinets did on their fibre.
#pragma once
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <string>

// What the boards of one link share: a slot a cabinet
struct LinkShared {
    static constexpr int MAX_NODES = 4;
    static constexpr uint32_t MAX_BLOCK = 0x1000;
    struct Node {
        std::atomic<uint32_t> session;   // goes up each time this board joins the link
        std::atomic<uint32_t> joined;    // 1 while it waits for the others or runs the link
        std::atomic<uint32_t> seq;       // blocks left here since it joined
        std::atomic<uint32_t> pid;       // the copy of the program that has this slot (its process)
        std::atomic<uint64_t> window;    // ...and its window (a versus on one PC: the keyboard goes to player 1's)
        std::atomic<uint32_t> entered;   // a versus from the menu: this copy is at the linked game's selects (versus_entry_frame)
        std::atomic<uint32_t> rumble[4];  // a versus on one PC: this player's pad motors (low, high, left and right
                                          // trigger, 0..65535), the strongest since player 1's copy last took them
        std::atomic<uint64_t> call;      // a versus on one PC: this copy's last spoken call (claim_call: ms << 24 | node << 16 | MIDI bytes 2-3)
        uint8_t block[2][MAX_BLOCK];     // the last two of them (seq & 1)
    };
    Node node[MAX_NODES];
    // A versus on one PC (app.cpp): what its copies of the program tell each other besides the game's blocks
    std::atomic<int32_t> solo_distance[2]; // signed metres around the course, INT32_MIN off the grid
    std::atomic<int32_t> human_across_cm;  // VS CPU: P1 relative to the road centre
    std::atomic<uint32_t> course_vote;      // solo: 0 until P1 locks in a card, then its index + 1
    std::atomic<uint32_t> human_frames;    // VS CPU ends with the human's clock
    std::atomic<uint32_t> host_menu;        // player 1's copy has the menus: its pause is everybody's
    std::atomic<uint32_t> paused;           // the game stands still (player 1's pause): no cabinet is late meanwhile
    std::atomic<uint32_t> pause_requests;   // a player without the menus asked for the pause (a count)
    std::atomic<uint32_t> entry_requests;   // a player pressed START in the attract: everybody joins (a count)
    std::atomic<uint32_t> settings_changes; // the copy with the menus saved its options: the others read them again (a count)
    std::atomic<uint64_t> call_last;        // the last call any copy claimed (claim_call), as Node.call
};

class LinkBoard {
public:
    enum class State { Start, Init, Testing, Ready, Error };

    // This cabinet is `node` (0 the MASTER, CAR 1) of `nodes` on the link
    // called `name`: the memory by that name is made or, if another copy of
    // the program has made it, joined. false: the link could not be opened
    bool open(const std::string& name, int node, int nodes);
    // The same over a piece of memory the caller has (tests)
    void attach(LinkShared* shared, int node, int nodes);
    bool active() const { return shared_ != nullptr; }
    // The operator's LINK TYPE this cabinet must have: 1 MASTER (CAR 1), 2 SLAVE (CAR 2)...
    int link_type() const { return node_ + 1; }
    // How long a board waits for the others' block before the link counts as broken
    void set_timeout_ms(int ms) { timeout_ms_ = ms; }

    // The game's accesses to 0xC0000000-0xC003FFFF
    uint8_t read8(uint32_t a) const;
    void write8(uint32_t a, uint8_t v);
    // Once per game frame
    void frame();
    // The program is ending: the other cabinets see this one leave at once
    void close();

    State state() const { return state_; }
    // The link came up and then a cabinet left or stopped answering (asked from any thread)
    bool broken() const { return broken_; }
    // Whether that process is one of the link's cabinets (this one too): the
    // windows of a versus on one PC share the focus (app_input.cpp)
    bool cabinet_process(uint32_t pid) const;

    // A versus on one PC: the copies' notes to each other (LinkShared; nothing without a link)
    void set_window(uint64_t hwnd) { if (shared_) shared_->node[node_].window = hwnd; }
    uint64_t window_of(int node) const { return shared_ ? shared_->node[node].window.load() : 0; }
    // Each copy at the linked game's selects: they all come in together (runtime.cpp, versus_entry_frame)
    void set_entered(bool on) { if (shared_ && bool(shared_->node[node_].entered) != on) shared_->node[node_].entered = on; }
    // A versus on one PC: only player 1's copy (the one in front, with the keyboard) drives the pads'
    // motors, so no two programs ever send a pad orders. The others leave theirs here (app_input.cpp)
    void add_rumble(const float v[4]) {
        if (!shared_) return;
        for (int k = 0; k < 4; k++) {
            const uint32_t want = uint32_t(std::clamp(v[k], 0.0f, 1.0f) * 65535.0f);
            std::atomic<uint32_t>& slot = shared_->node[node_].rumble[k];
            uint32_t had = slot.load();
            while (want > had && !slot.compare_exchange_weak(had, want)) {}
        }
    }
    void take_rumble(int node, float v[4]) {
        for (int k = 0; k < 4; k++) v[k] = shared_ ? float(shared_->node[node].rumble[k].exchange(0)) / 65535.0f : 0.0f;
    }
    bool entered_here() const { return shared_ && shared_->node[node_].entered; }
    bool all_entered() const {
        for (int i = 0; shared_ && i < nodes_; i++)
            if (!shared_->node[i].entered) return false;
        return true;
    }
    void set_distance(int m, int across_cm = 0) {
        if (!shared_ || node_ >= 2) return;
        if (node_ == 0) shared_->human_across_cm = across_cm;
        shared_->solo_distance[node_] = m;
    }
    int human_ahead() const {
        if (!shared_) return INT32_MAX;
        const int human = shared_->solo_distance[0], cpu = shared_->solo_distance[1];
        return human == INT32_MIN || cpu == INT32_MIN ? INT32_MAX : human - cpu;
    }
    int human_across_cm() const { return shared_ ? shared_->human_across_cm.load() : 0; }
    int rival_gap() const {
        if (!shared_) return 0;
        const int a = shared_->solo_distance[0], b = shared_->solo_distance[1];
        return a == INT32_MIN || b == INT32_MIN ? 0 : b - a;
    }
    void set_course_vote(uint32_t vote) { if (shared_) shared_->course_vote = vote; }
    uint32_t course_vote() const { return shared_ ? shared_->course_vote.load() : 0; }
    void set_human_frames(uint32_t frames) { if (shared_) shared_->human_frames = frames; }
    uint32_t human_frames() const { return shared_ ? shared_->human_frames.load() : 0; }
    void set_host_menu(bool on) { if (shared_) shared_->host_menu = on; }
    bool host_menu() const { return shared_ && shared_->host_menu; }
    void set_paused(bool on) { if (shared_ && bool(shared_->paused) != on) shared_->paused = on, notify(); }
    bool paused() const { return shared_ && shared_->paused; }
    void request_pause() { if (shared_) shared_->pause_requests++; }
    void request_entry() { if (shared_) entries_seen_ = ++shared_->entry_requests; }
    // true once for each request made since the last call (entries: the other copies' only)
    bool take_pause_request();
    bool take_entry_request();
    void settings_changed() { if (shared_) settings_seen_ = ++shared_->settings_changes; }
    bool take_settings_change();
    uint32_t exchanges() const { return seq_; }   // blocks exchanged since the link came up
    // A versus on one PC: the co-drivers (and the announcer) of the copies would talk over each
    // other. A spoken call (MIDI a0 17/18/19 xx: key = its bytes 2-3) the other copy has just
    // said too is said once (Skip); another call while the other copy's is still being said
    // goes quieter (Quiet). now_ms: a clock all the copies share (steady_clock)
    enum class Call { Say, Quiet, Skip };
    static constexpr uint64_t SAME_CALL_MS = 1200, TALKING_MS = 1200;
    Call claim_call(uint16_t key, uint64_t now_ms);

private:
    void write_reg(uint32_t reg, uint16_t v);
    void reset();
    void join();
    void leave();
    bool peers_joined() const;
    void go_ready();
    bool exchange();
    void notify();       // wakes the boards waiting for this one
    void wait_brief();   // until another board has something new, or a moment
    bool peer_gone(int j);   // that cabinet's copy of the program has ended (however it did)
    uint8_t* board() { return comm_[ext_ ^ 1]; }   // the half of the shared RAM the board has this frame
    uint16_t prog16(uint32_t at) const { return uint16_t(prog_[at] | prog_[at + 1] << 8); }

    LinkShared* shared_ = nullptr;
    int node_ = 0, nodes_ = 1;
    int timeout_ms_ = 10000;
    std::atomic<State> state_{State::Start};   // game thread writes, loading screen reads
    bool running_ = false, joined_ = false;
    uint16_t irq_ack_ = 0, status0_ = 0, status1_ = 0;
    uint8_t latch_ = 0;                      // byte 0 of the register being written
    uint32_t block_ = 0;                     // bytes a cabinet sends each frame
    uint16_t counter_ = 0;
    uint32_t seq_ = 0;
    uint32_t peer_session_[LinkShared::MAX_NODES] = {};
    void* wake_[LinkShared::MAX_NODES] = {};   // an event a cabinet (open()): set by the others when they leave a block
    std::atomic<bool> broken_{false};
    void* peer_process_[LinkShared::MAX_NODES] = {};   // the other cabinets' processes, to see them end
    uint32_t peer_pid_[LinkShared::MAX_NODES] = {};
    uint32_t pauses_seen_ = 0, entries_seen_ = 0, settings_seen_ = 0;
    int ext_ = 0;                            // the half of the shared RAM the game sees
    uint8_t comm_[2][0x10000] = {};
    uint8_t prog_[0x10000] = {};
};

extern LinkBoard g_link;   // runtime.cpp
