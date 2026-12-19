// The link board (link_board.cpp) driven as the game drives it (0x79238 the
// RAM test, 0x79318 / 0x7944C the commands, 0x79560 the network check, then a
// block a frame): two, three and four cabinets over one piece of memory, each
// on its own thread, must see each other's blocks round the ring two frames
// late, and a cabinet that stops must be noticed by the others
#include <atomic>
#include <cstdio>
#include <memory>
#include <thread>
#include <vector>

#include "link_board.h"

static std::atomic<int> g_failed{0};
#define CHECK(cond) do { if (!(cond)) { printf("FAILED line %d: %s\n", __LINE__, #cond); g_failed++; } } while (0)

// The game's 32-bit accesses, a byte at a time as the runtime makes them
static uint32_t rd32(const LinkBoard& b, uint32_t a) {
    return uint32_t(b.read8(a)) << 24 | b.read8(a + 1) << 16 | b.read8(a + 2) << 8 | b.read8(a + 3);
}
static void wr32(LinkBoard& b, uint32_t a, uint32_t v) {
    for (int i = 0; i < 4; i++) b.write8(a + i, uint8_t(v >> (24 - 8 * i)));
}
// A board register as 0x7A1D4 reads it and 0x7A288 writes it
static uint16_t reg(const LinkBoard& b, uint32_t a) {
    uint32_t w = rd32(b, a);
    CHECK(!(w & 0x80));   // (the game reads again while the swapped word is negative)
    return uint16_t((w >> 24) | ((w >> 8) & 0xFF00));
}
static void set_reg(LinkBoard& b, uint32_t a, uint16_t v) { wr32(b, a, uint32_t(v & 0xFF) << 24 | uint32_t(v >> 8) << 16); }

constexpr uint32_t STATUS0 = 0xC0010110, STATUS1 = 0xC0010114, RUN = 0xC0010180, ACK = 0xC0010000;

// One command and the wait for its answer; the frames it took
static int command(LinkBoard& b, uint16_t cmd) {
    set_reg(b, STATUS0, cmd);
    set_reg(b, ACK, 0);
    int frames = 0;
    while (reg(b, STATUS0) & 0x8000) {
        b.frame();
        if (++frames > 100) break;
    }
    return frames;
}

// A cabinet from power on to `frames` frames of linked play; stop_at: it
// stops there without a word (0: it does not)
static void cabinet(LinkShared* shared, int node, int nodes, int frames, int stop_at, bool may_break, std::atomic<int>* broken) {
    auto board = std::make_unique<LinkBoard>();
    LinkBoard& b = *board;
    b.attach(shared, node, nodes);
    b.set_timeout_ms(300);
    CHECK(b.link_type() == node + 1);

    // The program RAM holds what is written (bytes 0 and 1 of each word)
    wr32(b, 0xC0020000, 0xAAAA0000);
    CHECK(rd32(b, 0xC0020000) == 0xAAAA0000);
    wr32(b, 0xC0020000, 0x5555FFFF);
    CHECK(rd32(b, 0xC0020000) == 0x55550000);
    // Its settings: the place (0 the master), the RAM's size, the block's
    wr32(b, 0xC0020800, uint32_t(node) << 24);
    wr32(b, 0xC0020804, 0x00400000);
    wr32(b, 0xC0020808, 0x00080000);

    CHECK(reg(b, STATUS1) == 0);   // (stopped: registers read 0)
    set_reg(b, STATUS0, 0x8000);
    set_reg(b, ACK, 0);
    wr32(b, RUN, 0x01000000);
    for (int i = 0; i < 100 && (reg(b, STATUS0) & 0x8000); i++) b.frame();
    CHECK(!(reg(b, STATUS0) & 0x8000));
    CHECK(command(b, 0x9000) <= 2);
    CHECK((reg(b, STATUS0) & 0xFFF) == 0);
    for (int cmd : {0xB001, 0xA000, 0xB000, 0xA000}) CHECK(command(b, uint16_t(cmd)) <= 2);
    set_reg(b, STATUS0, 0xF000);   // (the game does not wait for this one)
    set_reg(b, ACK, 0);

    // CHECKING NETWORK (0x79560): 0 or 0x800 first, then 0x2000 with the counts
    int step = 0;
    uint16_t s1 = 0;
    for (int i = 0; i < 200000 && step < 3; i++) {
        s1 = reg(b, STATUS1);
        if (step == 0 && !(s1 & 0xF7FF)) step = 1;
        else if (step == 1 && s1 != 0x800) step = 2;
        if (step == 2) {
            if ((s1 & 0xE000) == 0x2000) { step = 3; break; }
            CHECK((s1 & 0xE000) != 0x4000 && (s1 & 0xE000) != 0x6000);
        }
        b.frame();
        std::this_thread::yield();
    }
    CHECK(step == 3);
    if (step != 3) return;
    CHECK(((s1 >> 5) & 0x1F) == nodes);
    CHECK((s1 & 0x1F) == node + 1);

    // Linked: this cabinet's block out at 0x100, the others' in from 0x900,
    // the cabinet before it first and its own last, two frames late
    for (int t = 0; t < frames; t++) {
        if ((reg(b, STATUS1) & 0xE000) != 0x2000) {   // the link broke (the game would restart)
            (*broken)++;
            CHECK(may_break);   // only when somebody stopped
            wr32(b, RUN, 0);
            return;
        }
        if (t >= 2) {
            for (int s = 0; s < nodes; s++) {
                const int from = ((node - 1 - s) % nodes + nodes) % nodes;
                const uint32_t at = 0xC0000900 + uint32_t(s) * 0x800;
                CHECK(rd32(b, at) == (uint32_t(from) << 24 | uint32_t(t - 2)));
                CHECK(rd32(b, at + 0x7FC) == ~(uint32_t(from) << 24 | uint32_t(t - 2)));
            }
        }
        wr32(b, 0xC0000100, uint32_t(node) << 24 | uint32_t(t));
        wr32(b, 0xC00008FC, ~(uint32_t(node) << 24 | uint32_t(t)));
        if (stop_at && t == stop_at) return;   // (as a process that dies: nothing said)
        b.frame();
    }
    CHECK(b.exchanges() == uint32_t(frames));
    wr32(b, RUN, 0);   // the game's reset of the board: it leaves the link
}

static void run(int nodes, int frames, int stopper) {
    auto shared = std::make_unique<LinkShared>();
    std::atomic<int> broken{0};
    std::vector<std::thread> threads;
    for (int n = 0; n < nodes; n++)
        threads.emplace_back(cabinet, shared.get(), n, nodes, frames, n == stopper ? frames / 2 : 0, stopper >= 0, &broken);
    for (auto& t : threads) t.join();
    if (stopper >= 0) CHECK(broken == nodes - 1);
    else CHECK(broken == 0);
}

// The hidden CPU cabinet sees the human timeout and its reset on a rematch.
static void duel() {
    auto shared = std::make_unique<LinkShared>();
    auto host = std::make_unique<LinkBoard>(), cpu = std::make_unique<LinkBoard>();
    host->attach(shared.get(), 0, 2);
    cpu->attach(shared.get(), 1, 2);
    CHECK(!cpu->human_frames());
    host->set_course_vote(5);
    CHECK(cpu->course_vote() == 5);
    host->set_course_vote(0);
    CHECK(!cpu->course_vote());
    host->set_distance(125, -140);
    cpu->set_distance(160);
    CHECK(host->rival_gap() == 35);
    CHECK(cpu->human_ahead() == -35 && cpu->human_across_cm() == -140);
    cpu->set_distance(94);
    CHECK(host->rival_gap() == -31 && cpu->human_ahead() == 31);
    host->set_distance(INT32_MIN);
    CHECK(!host->rival_gap());
    CHECK(cpu->human_ahead() == INT32_MAX && cpu->human_across_cm() == 0);
    host->set_human_frames(1200);
    CHECK(cpu->human_frames() == 1200);
    host->set_human_frames(0);
    CHECK(!cpu->human_frames());
}

// The co-drivers of a versus on one PC (claim_call): the same call twice within
// SAME_CALL_MS is said once; another call while the other copy's is said goes quieter
static void calls() {
    using C = LinkBoard::Call;
    auto shared = std::make_unique<LinkShared>();
    auto a = std::make_unique<LinkBoard>(), b = std::make_unique<LinkBoard>();
    a->attach(shared.get(), 0, 2);
    b->attach(shared.get(), 1, 2);
    const uint64_t t = 1000000;
    CHECK(a->claim_call(0x1805, t) == C::Say);          // nobody talking
    CHECK(b->claim_call(0x1805, t + 300) == C::Skip);   // the same call, 0.3 s later: once
    CHECK(b->claim_call(0x1906, t + 500) == C::Quiet);  // another call while a's is said
    CHECK(a->claim_call(0x1805, t + 600) == C::Quiet);  // a's own call again (its next lap, say): said, b talks
    CHECK(a->claim_call(0x1906, t + 700) == C::Skip);   // b said it just now
    CHECK(b->claim_call(0x1805, t + 5000) == C::Say);   // much later: said, nobody talking
    CHECK(a->claim_call(0x1805, t + 4990) == C::Skip);  // (a clock read a moment earlier than the other copy's)
    // the same call from both at the same moment: exactly one says it
    for (int round = 0; round < 200; round++) {
        const uint64_t at = t + 100000 + uint64_t(round) * 10000;
        std::atomic<int> said{0};
        std::thread ta([&] { said += a->claim_call(0x1700, at) != C::Skip; });
        std::thread tb([&] { said += b->claim_call(0x1700, at) != C::Skip; });
        ta.join(), tb.join();
        CHECK(said == 1);
    }
}

int main() {
    duel();
    calls();
    run(2, 400, -1);
    run(3, 300, -1);
    run(4, 300, -1);
    run(2, 100, 1);   // the slave stops: the master notices
    run(3, 100, 0);   // the master stops: both slaves notice
    if (g_failed) { printf("%d checks failed\n", g_failed.load()); return 1; }
    printf("link_board: all correct\n");
    return 0;
}
