// Phase 0 spike: Dynarmic A64 as the Horizon EL0 engine. Host-side harness.
// Build: see build.sh. Same source builds for x86_64 macOS (runs here) and aarch64-apple-ios (cross-compile).
#include <dynarmic/interface/A64/a64.h>
#include <dynarmic/interface/A64/config.h>

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <vector>
#include <sys/mman.h>
#include <unistd.h>

#include "guest_code.h"

#if defined(__aarch64__) && defined(__APPLE__)
#include <mach/mach.h>
#include <mach/vm_map.h>
#endif

using namespace Dynarmic;
using Clock = std::chrono::steady_clock;
static double secs(Clock::time_point a, Clock::time_point b) { return std::chrono::duration<double>(b - a).count(); }

static constexpr size_t kGuestPage = 4096;
static constexpr size_t kAddrBits = 32;                    // per-process table: 2^20 entries * 8 B = 8 MiB
static constexpr uint64_t kCodeBase = 0x10000000;
static constexpr uint64_t kDataBase = 0x20000000;

static int failures = 0;
#define CHECK(cond, ...) do { if (!(cond)) { ++failures; printf("  FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

// One Horizon-style process: its own software page table, its own Jit (own translation cache).
// TXM-style executable memory: one RX region plus an RW alias of the same pages, created with vm_remap.
// On a TXM iPhone the RX region comes from the debugger (Husk: BreakGetJITMapping); here the stand-in is a
// MAP_JIT mapping. Only compiled for arm64 Apple targets; the arm64 backend consumes it via UserConfig.
static bool g_alias_jit = false;
struct AliasedCode {
    void* rx = nullptr; void* rw = nullptr; size_t size = 0;
#if defined(__aarch64__) && defined(__APPLE__)
    explicit AliasedCode(size_t n) : size(n) {
        rx = mmap(nullptr, n, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_ANON | MAP_PRIVATE | MAP_JIT, -1, 0);
        if (rx == MAP_FAILED) { perror("mmap MAP_JIT"); abort(); }
        vm_address_t addr = 0; vm_prot_t cur, max;
        kern_return_t kr = vm_remap(mach_task_self(), &addr, n, 0, VM_FLAGS_ANYWHERE, mach_task_self(), (vm_address_t)rx, FALSE, &cur, &max, VM_INHERIT_NONE);
        if (kr != KERN_SUCCESS) { printf("vm_remap failed %d\n", kr); abort(); }
        rw = (void*)addr;
        if (mprotect(rw, n, PROT_READ | PROT_WRITE) != 0) { perror("mprotect rw alias"); abort(); }
    }
#else
    explicit AliasedCode(size_t) { abort(); }
#endif
};

struct Process final : A64::UserCallbacks {
    std::unique_ptr<AliasedCode> alias;
    void** table = nullptr;
    size_t table_bytes = 0;
    std::unique_ptr<A64::Jit> jit;
    uint64_t tpidr = 0, tpidrro = 0;
    uint64_t cntpct = 1000;
    // observed events
    std::vector<uint32_t> svcs;
    uint64_t svc_x0 = 0, svc_x4 = 0, svc_x8 = 0;
    uint64_t fault_addr = ~0ull; bool fault_is_write = false; uint64_t accesses_after_fault = 0;
    uint64_t slow_reads = 0, slow_writes = 0;
    uint64_t code_fetches = 0;

    Process() {
        table_bytes = (size_t(1) << (kAddrBits - 12)) * sizeof(void*);
        table = (void**)mmap(nullptr, table_bytes, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
        A64::UserConfig cfg;
        cfg.callbacks = this;
        cfg.page_table = table;
        cfg.page_table_address_space_bits = kAddrBits;
        cfg.silently_mirror_page_table = false;
        cfg.detect_misaligned_access_via_page_table = 16 | 32 | 64 | 128;
        cfg.only_detect_misalignment_via_page_table_on_page_boundary = true;
        cfg.tpidr_el0 = &tpidr;
        cfg.tpidrro_el0 = &tpidrro;
        cfg.enable_cycle_counting = false;
        cfg.check_halt_on_memory_access = getenv("NO_CHECK_HALT") == nullptr;   // precise data aborts: stop right after the faulting access
        cfg.wall_clock_cntpct = true;
        cfg.code_cache_size = 16 * 1024 * 1024;
#if defined(__aarch64__) && defined(__APPLE__)
        if (g_alias_jit) { alias = std::make_unique<AliasedCode>(cfg.code_cache_size); cfg.code_cache_rw = alias->rw; cfg.code_cache_rx = alias->rx; }
#endif
        jit = std::make_unique<A64::Jit>(cfg);
    }
    ~Process() { jit.reset(); munmap(table, table_bytes); }

    void map4k(uint64_t guest, void* host) { table[guest >> 12] = host; }
    void unmap4k(uint64_t guest) { table[guest >> 12] = nullptr; }
    uint8_t* host(uint64_t va) const {
        void* p = table[va >> 12];
        return p ? (uint8_t*)p + (va & 0xfff) : nullptr;
    }
    void note_fault(uint64_t a, bool w) {
        if (fault_addr == ~0ull) { fault_addr = a; fault_is_write = w; jit->HaltExecution(HaltReason::MemoryAbort); } else ++accesses_after_fault;
    }
    template <class T> T rd(uint64_t va) {
        ++slow_reads;
        T v{}; auto* dst = (uint8_t*)&v;
        for (size_t i = 0; i < sizeof(T); ++i) { auto* p = host(va + i); if (!p) { note_fault(va + i, false); return 0; } dst[i] = *p; }
        return v;
    }
    template <class T> void wr(uint64_t va, T v) {
        ++slow_writes;
        auto* src = (uint8_t*)&v;
        for (size_t i = 0; i < sizeof(T); ++i) { auto* p = host(va + i); if (!p) { note_fault(va + i, true); return; } *p = src[i]; }
    }
    std::optional<uint32_t> MemoryReadCode(uint64_t va) override { ++code_fetches; auto* p = host(va); if (!p) return std::nullopt; uint32_t v; memcpy(&v, p, 4); return v; }
    uint8_t MemoryRead8(uint64_t a) override { return rd<uint8_t>(a); }
    uint16_t MemoryRead16(uint64_t a) override { return rd<uint16_t>(a); }
    uint32_t MemoryRead32(uint64_t a) override { return rd<uint32_t>(a); }
    uint64_t MemoryRead64(uint64_t a) override { return rd<uint64_t>(a); }
    A64::Vector MemoryRead128(uint64_t a) override { return {rd<uint64_t>(a), rd<uint64_t>(a + 8)}; }
    void MemoryWrite8(uint64_t a, uint8_t v) override { wr(a, v); }
    void MemoryWrite16(uint64_t a, uint16_t v) override { wr(a, v); }
    void MemoryWrite32(uint64_t a, uint32_t v) override { wr(a, v); }
    void MemoryWrite64(uint64_t a, uint64_t v) override { wr(a, v); }
    void MemoryWrite128(uint64_t a, A64::Vector v) override { wr(a, v[0]); wr(a + 8, v[1]); }
    void InterpreterFallback(uint64_t pc, size_t) override { printf("interpreter fallback at %llx\n", (unsigned long long)pc); abort(); }
    void ExceptionRaised(uint64_t pc, A64::Exception e) override { printf("  exception %d at %llx\n", (int)e, (unsigned long long)pc); jit->HaltExecution(); }
    void CallSVC(uint32_t swi) override {
        svcs.push_back(swi);
        // Horizon-kernel-shaped dispatch point: guest regs are readable/writable here, run continues after return.
        if (swi == 0x77) { svc_x0 = jit->GetRegister(0); svc_x4 = jit->GetRegister(4); svc_x8 = jit->GetRegister(8); jit->SetRegister(0, 0xdeadbeef); }
        else if (swi == 0) jit->HaltExecution();
    }
    void AddTicks(uint64_t) override {}
    uint64_t GetTicksRemaining() override { return ~0ull; }
    uint64_t GetCNTPCT() override { return cntpct; }

    // Run() returns early with CacheInvalidation after InvalidateCacheRange; the kernel wrapper must re-enter.
    HaltReason run() {
        HaltReason hr;
        do { hr = jit->Run(); } while (Has(hr, HaltReason::CacheInvalidation));
        return hr;
    }
    void load_code(uint64_t va, const uint32_t* w, size_t n) {
        for (size_t i = 0; i < n; ++i) memcpy(host(va + i * 4), &w[i], 4);
    }
    void start(uint64_t pc, uint64_t x2, uint64_t x3) {
        jit->ClearHalt(); jit->ClearHalt(HaltReason::MemoryAbort); jit->SetPC(pc); jit->SetSP(0);
        jit->SetRegister(2, x2); jit->SetRegister(3, x3);
        svcs.clear(); fault_addr = ~0ull; accesses_after_fault = 0;
    }
};

// A 16 KiB host page (iOS page size) carved into four independent 4 KiB guest pages.
struct HostArena {
    size_t bytes; uint8_t* base;
    explicit HostArena(size_t b) : bytes(b) { base = (uint8_t*)mmap(nullptr, b, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0); }
    ~HostArena() { munmap(base, bytes); }
};

static void test_basic(size_t iters, bool timed) {
    HostArena arena(64 * 1024);
    Process p;
    p.map4k(kCodeBase, arena.base);
    p.map4k(kDataBase, arena.base + 4096);
    p.load_code(kCodeBase, kGuestCode, sizeof(kGuestCode) / 4);
    p.start(kCodeBase, kDataBase, iters);
    auto t0 = Clock::now();
    p.run();
    auto t1 = Clock::now();
    CHECK(p.svcs.size() == 2 && p.svcs[0] == 0x77 && p.svcs[1] == 0, "svc sequence");
    CHECK(p.svc_x0 == iters, "x0=%llu", (unsigned long long)p.svc_x0);
    CHECK(p.svc_x8 == 1, "x8");
    CHECK(p.jit->GetRegister(0) == 0xdeadbeef, "svc handler wrote x0");
    CHECK(p.jit->GetRegister(6) == 1000, "cntpct via callback = %llu", (unsigned long long)p.jit->GetRegister(6));
    uint64_t stored; memcpy(&stored, arena.base + 4096, 8);
    CHECK(stored == iters, "guest store reached backing");
    if (timed) {
        double dt = secs(t0, t1);
        double ginstr = double(iters) * 7 + 12;
        printf("  guest loop: %zu iters, %.0f guest instr, %.4f s => %.1f M guest instr/s (incl. one-time translate)\n", iters, ginstr, dt, ginstr / dt / 1e6);
        printf("  slow-path callbacks during loop: reads=%llu writes=%llu (0 => load/store stayed in JIT'd page-table fast path)\n", (unsigned long long)p.slow_reads, (unsigned long long)p.slow_writes);
    }
}

static void test_4k_in_16k() {
    printf("[T2] 4 KiB guest pages inside one 16 KiB host page, arbitrary remap, no mprotect/mmap\n");
    HostArena arena(16384);
    Process p;
    // Guest pages 0x20000000..0x20003000 map to the SAME 16 KiB host page in reversed order.
    for (int i = 0; i < 4; ++i) p.map4k(kDataBase + i * 4096, arena.base + (3 - i) * 4096);
    p.map4k(kCodeBase, arena.base); // code aliases host slice 0 as well (same bytes as guest data page 3) -> use separate arena instead
    HostArena code(16384);
    p.map4k(kCodeBase, code.base);
    p.load_code(kCodeBase, kGuestCode, sizeof(kGuestCode) / 4);
    // Write through guest page 2 (guest 0x20002000): must land in host slice 1.
    p.start(kCodeBase, kDataBase + 0x2000 + 0x10, 5);
    p.run();
    uint64_t v; memcpy(&v, arena.base + 1 * 4096 + 0x10, 8);
    CHECK(v == 5, "reversed remap: host slice 1 offset 0x10 = %llu", (unsigned long long)v);
    // Unmap guest page 1; a guest store there must fault via the callback, not crash the host.
    p.unmap4k(kDataBase + 0x1000);
    p.start(kCodeBase, kDataBase + 0x1008, 3);
    p.run();
    CHECK(p.fault_addr == kDataBase + 0x1008 && p.fault_is_write, "unmapped 4K page faulted at %llx", (unsigned long long)p.fault_addr);
    CHECK(p.accesses_after_fault == 0, "precise abort: %llu guest accesses ran after the faulting one", (unsigned long long)p.accesses_after_fault);
    printf("  fault delivered via callback, halted with MemoryAbort; guest accesses after the faulting one: %llu\n", (unsigned long long)p.accesses_after_fault);
    // Page-straddling 8-byte store across two guest pages whose host slices are NOT adjacent.
    p.map4k(kDataBase + 0x1000, arena.base + 2 * 4096);
    p.start(kCodeBase, kDataBase + 0x1ffc, 2);   // 8-byte store at 0x...1ffc crosses into guest page 2
    p.run();
    CHECK(p.fault_addr == ~0ull, "straddle store ok");
    uint64_t lo = 0, hi = 0; memcpy(&lo, arena.base + 2 * 4096 + 0xffc, 4); memcpy(&hi, arena.base + 1 * 4096, 4);
    CHECK(lo == 2 && hi == 0, "straddle split lo=%llu hi=%llu", (unsigned long long)lo, (unsigned long long)hi);
    printf("  page-straddle accesses went to callback (slow_writes=%llu) and landed in non-adjacent slices\n", (unsigned long long)p.slow_writes);
}

static void test_overlap() {
    printf("[T3] two guest processes, same VAs, separate host backing, interleaved\n");
    HostArena a(32768), b(32768);
    Process pa, pb;
    for (auto* pp : {&pa, &pb}) { (void)pp; }
    pa.map4k(kCodeBase, a.base); pa.map4k(kDataBase, a.base + 4096);
    pb.map4k(kCodeBase, b.base); pb.map4k(kDataBase, b.base + 4096);
    pa.load_code(kCodeBase, kGuestCode, sizeof(kGuestCode) / 4);
    pb.load_code(kCodeBase, kGuestCode, sizeof(kGuestCode) / 4);
    for (int round = 0; round < 3; ++round) {
        pa.start(kCodeBase, kDataBase, 100 + round); pa.run();
        pb.start(kCodeBase, kDataBase, 900 + round); pb.run();
        uint64_t va, vb; memcpy(&va, a.base + 4096, 8); memcpy(&vb, b.base + 4096, 8);
        CHECK(va == 100u + round && vb == 900u + round, "round %d a=%llu b=%llu", round, (unsigned long long)va, (unsigned long long)vb);
    }
    printf("  per-process page table: %zu MiB virtual (%zu-bit space), RSS cost = touched slices only\n", pa.table_bytes >> 20, kAddrBits);
    printf("  distinct Jit instances -> distinct translation caches (no cross-process aliasing at same VA)\n");
}

static void test_smc() {
    printf("[T4] guest code lives in guest memory (copied/translated, never executed in place); invalidate on rewrite\n");
    HostArena arena(32768);
    Process p;
    p.map4k(kCodeBase, arena.base); p.map4k(kDataBase, arena.base + 4096);
    p.load_code(kCodeBase, kGuestCode, sizeof(kGuestCode) / 4);
    p.start(kCodeBase, kDataBase, 10); p.run();
    CHECK(p.svc_x0 == 10, "first run");
    // Patch "add x0,x0,#1" (0x91000400) into "add x0,x0,#2"-- loop then overshoots; make it exit via cmp x0,x1 b.ne ... use x1=11 odd? simpler: patch mov x8,#1 to mov x8,#9.
    uint32_t patched = 0xd2800128; // mov x8, #9
    memcpy(arena.base + 10 * 4, &patched, 4);
    p.start(kCodeBase, kDataBase, 10); p.run();
    CHECK(p.svc_x8 == 1, "stale translation still used before invalidation (x8=%llu)", (unsigned long long)p.svc_x8);
    p.jit->InvalidateCacheRange(kCodeBase, sizeof(kGuestCode));
    p.start(kCodeBase, kDataBase, 10); p.run();
    CHECK(p.svc_x8 == 9, "after InvalidateCacheRange x8=%llu", (unsigned long long)p.svc_x8);
    printf("  instruction fetches via MemoryReadCode callback: %llu\n", (unsigned long long)p.code_fetches);
}

static void test_translate_rate() {
    printf("[T5] cold translation cost: straight-line guest code, 1 block per 16 instr\n");
    const size_t N = 256 * 1024;                    // guest instructions (1 MiB of code)
    HostArena arena(N * 4 + 65536);
    Process p;
    p.table_bytes = p.table_bytes;
    for (size_t off = 0; off < N * 4 + 4096 * 8; off += 4096) p.map4k(kCodeBase + off, arena.base + off);
    std::vector<uint32_t> code;
    for (size_t i = 0; i < N; ++i) {
        if (i % 16 == 15) code.push_back(0x14000001);          // b +4  (ends the block)
        else code.push_back(0x91000400 + ((i % 8) << 10));     // add x0,x0,#imm
    }
    code.push_back(0xd4000001);                                 // svc #0 -> halt
    p.load_code(kCodeBase, code.data(), code.size());
    p.start(kCodeBase, kDataBase, 0);
    auto t0 = Clock::now(); p.run(); auto t1 = Clock::now();
    p.start(kCodeBase, kDataBase, 0);
    auto t2 = Clock::now(); p.run(); auto t3 = Clock::now();
    double cold = secs(t0, t1), warm = secs(t2, t3);
    printf("  cold: %.3f s for %zu guest instr => %.2f M guest instr/s translated+run; warm rerun %.4f s => %.0f M instr/s\n",
           cold, N, N / cold / 1e6, warm, N / warm / 1e6);
    printf("  fetches via callback: %llu\n", (unsigned long long)p.code_fetches);
}

static void native_baseline(size_t iters) {
    volatile uint64_t mem = 0;
    uint64_t x0 = 0, x4 = 0;
    auto t0 = Clock::now();
    for (uint64_t i = 1; i <= iters; ++i) { x0 = i; x4 ^= x0; mem = x0; uint64_t x5 = mem; x4 += x5; }
    auto t1 = Clock::now();
    double dt = secs(t0, t1);
    printf("[native] same loop as C on this host: %zu iters, %.4f s => %.1f M iter/s (x4=%llu)\n", iters, dt, iters / dt / 1e6, (unsigned long long)x4);
}

int main(int argc, char** argv) {
    size_t iters = 50'000'000ull;
    for (int i = 1; i < argc; ++i) { if (!strcmp(argv[i], "--alias-jit")) g_alias_jit = true; else iters = strtoull(argv[i], nullptr, 10); }
#if defined(__aarch64__)
    printf("host: aarch64\n");
#else
    printf("host: x86_64 (Dynarmic x64 backend; NOT the iOS arm64 backend)\n");
#endif
    printf("host page size: %ld\n", sysconf(_SC_PAGESIZE));
    printf("[T1] loop+SVC, page-table load/store fast path\n");
    test_basic(1000, false);
    if (getenv("DYN_EMIT_PCS")) return 0;   // emit-only dump mode (scratch patch), see README
    test_basic(iters, true);
    native_baseline(iters);
    test_4k_in_16k();
    test_overlap();
    test_smc();
    test_translate_rate();
    printf(failures ? "RESULT: %d FAILURES\n" : "RESULT: ALL CHECKS PASSED\n", failures);
    return failures != 0;
}
